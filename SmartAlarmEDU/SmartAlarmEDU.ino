#include <Wire.h>
#include <RTClib.h>
#include <SoftwareSerial.h>
#include <DFRobotDFPlayerMini.h>
#include <hd44780.h>
#include <hd44780ioClass/hd44780_I2Cexp.h>

// SmartAlarm EDU v3.4 - LCD I2C + RTC + MP3 (sin BUSY)
const byte PIN_BOTON = 2;
const byte PIN_BUZZER = 6;
const byte PIN_LED = 7;
SoftwareSerial mp3Serial(10, 11); // RX Arduino <- TX MP3; TX Arduino -> RX MP3
RTC_DS3231 rtc;
DFRobotDFPlayerMini mp3;
// Direccion verificada con escaner I2C
hd44780_I2Cexp lcd(0x27);
bool lcdOK = false;

const byte VOLUMEN = 20;
const int PREAVISO_MIN = 5;
const int INICIO_SIM = 7 * 60 + 50;
const int FIN_SIM = 15 * 60 + 15;
const unsigned long MS_MINUTO_SIM = 3000UL;
const unsigned long PULSACION_LARGA = 2000UL;
const unsigned long CAMBIO_MODO = 5000UL;
const unsigned long REBOTE = 40UL;
const unsigned long LED_MS = 5000UL;
// Margen fijo suficiente para los MP3 actuales (~9 a 12 segundos).
// Si cambias los archivos por audios mas largos, aumenta esta constante.
const unsigned long PROTECCION_AUDIO_MS = 13000UL;

struct Evento {
  byte hora, minuto, audio;
  bool preaviso;
  byte audioPreaviso;
  const char *nombre;
};

const Evento HORARIO[] = {
  {8, 0, 2, true, 1, "Inicio de clases"},
  {9, 50, 3, false, 0, "Primer recreo"},
  {10, 0, 5, true, 4, "Regreso del primer recreo"},
  {11, 50, 3, false, 0, "Segundo recreo"},
  {12, 0, 5, true, 4, "Regreso del segundo recreo"},
  {12, 55, 6, false, 0, "Almuerzo"},
  {13, 25, 8, true, 7, "Regreso del almuerzo"},
  {15, 15, 9, false, 0, "Salida escolar"}
};
const byte NUM_EVENTOS = sizeof(HORARIO) / sizeof(HORARIO[0]);

enum Modo { REAL, SIMULACION };
Modo modo = REAL;
bool rtcOK = false;
bool mp3OK = false;
uint32_t ultimoMinutoRTC = 0;

int minutoSim = INICIO_SIM;
unsigned long acumuladorSim = 0;
unsigned long ultimaActualizacionSim = 0;

bool audioOrdenado = false;
unsigned long instanteOrdenAudio = 0;
bool simulacionFinalizada = false;
// Mensaje visible en LCD durante el tiempo de proteccion de audio.
// No se bloquea el reloj real; solo se muestra un aviso temporal.
enum TipoAviso { ALARMA_PRINCIPAL, PREAVISO, PRUEBA_MANUAL };
TipoAviso tipoLCD = ALARMA_PRINCIPAL;
const char *nombreLCD = "";
unsigned long ultimoLCD = 0;
bool forzarLCD = true;

bool ledActivo = false;
unsigned long instanteLed = 0;

// Cola de un evento, util ante coincidencias de horario en modo real
bool pendiente = false;
byte audioPendiente = 0;
const char *nombrePendiente = nullptr;
TipoAviso tipoPendiente = ALARMA_PRINCIPAL;

bool lecturaAnterior = HIGH;
bool estadoEstable = HIGH;
unsigned long cambioLectura = 0;
unsigned long comienzoPulsacion = 0;

int enMinutos(byte h, byte m) { return (int)h * 60 + m; }

void imprimirHHMM(int minDia) {
  byte h = minDia / 60;
  byte m = minDia % 60;
  if (h < 10) Serial.print('0');
  Serial.print(h);
  Serial.print(':');
  if (m < 10) Serial.print('0');
  Serial.print(m);
}

bool diaEscolar(const DateTime &f) {
  byte d = f.dayOfTheWeek(); // 0 domingo, 6 sabado
  return d >= 1 && d <= 5;
}

// =======================================
// LCD 1602: texto fijo o desplazable
// =======================================
void escribirLinea(byte fila, const char *mensaje, byte desplazamiento = 0) {
  if (!lcdOK) return;
  char linea[17];
  byte longitud = strlen(mensaje);
  for (byte i = 0; i < 16; ++i) {
    byte posicion = desplazamiento + i;
    linea[i] = posicion < longitud ? mensaje[posicion] : ' ';
  }
  linea[16] = '\0';
  lcd.setCursor(0, fila);
  lcd.print(linea);
}

// Muestra HH:MM:SS en modo real y HH:MM en simulacion.
bool audioOcupado();

void actualizarLCD() {
  if (!lcdOK) return;
  unsigned long ahoraMS = millis();
  if (!forzarLCD && ahoraMS - ultimoLCD < 350UL) return;
  forzarLCD = false;
  ultimoLCD = ahoraMS;

  if (audioOcupado()) {
    if (tipoLCD == PREAVISO) escribirLinea(0, "PREAVISO");
    else if (tipoLCD == PRUEBA_MANUAL) escribirLinea(0, "PRUEBA MANUAL");
    else escribirLinea(0, "ALARMA ESCOLAR");

    byte largo = strlen(nombreLCD);
    byte paso = 0;
    if (largo > 16) {
      // Avanza una columna cada 500 ms y vuelve al inicio.
      paso = ((ahoraMS - instanteOrdenAudio) / 500UL) % (largo - 15);
    }
    escribirLinea(1, nombreLCD, paso);
    return;
  }

  char linea[17];
  if (modo == SIMULACION) {
    escribirLinea(0, "MODO SIMULACION");
    snprintf(linea, sizeof(linea), "HORA    %02d:%02d", minutoSim / 60,
             minutoSim % 60);
    escribirLinea(1, linea);
  } else {
    escribirLinea(0, "MODO REAL");
    if (rtcOK) {
      DateTime f = rtc.now();
      snprintf(linea, sizeof(linea), "HORA %02d:%02d:%02d",
               f.hour(), f.minute(), f.second());
      escribirLinea(1, linea);
    } else escribirLinea(1, "RTC NO DISPONIBLE");
  }
}

bool audioOcupado() {
  if (!mp3OK) return false;
  // Sin cable BUSY: esperar un tiempo fijo despues de cada play().
  // Antes de la primera orden, el reproductor esta libre.
  return audioOrdenado &&
         (millis() - instanteOrdenAudio < PROTECCION_AUDIO_MS);
}

void indicadores() {
  digitalWrite(PIN_LED, HIGH);
  instanteLed = millis();
  ledActivo = true;
  tone(PIN_BUZZER, 1000, 180);
}

void actualizarLED() {
  if (ledActivo && millis() - instanteLed >= LED_MS) {
    digitalWrite(PIN_LED, LOW);
    ledActivo = false;
  }
}

void reproducir(byte numero, const char *nombre, TipoAviso tipo = ALARMA_PRINCIPAL) {
  if (!mp3OK) {
    Serial.println(F("[ERROR] MP3 no disponible"));
    return;
  }
  Serial.print(F("[AUDIO #"));
  Serial.print(numero);
  Serial.print(F("] "));
  Serial.println(nombre);
  mp3.playMp3Folder(numero);
  audioOrdenado = true;
  instanteOrdenAudio = millis();
  nombreLCD = nombre;
  tipoLCD = tipo;
  forzarLCD = true;
  indicadores();
}

void solicitar(byte numero, const char *nombre, TipoAviso tipo = ALARMA_PRINCIPAL) {
  if (!mp3OK) {
    Serial.println(F("[ERROR] MP3 no disponible"));
    return;
  }
  if (audioOcupado()) {
    if (!pendiente) {
      pendiente = true;
      audioPendiente = numero;
      nombrePendiente = nombre;
      tipoPendiente = tipo;
      Serial.println(F("[COLA] Evento pendiente"));
    } else {
      Serial.println(F("[AVISO] Cola llena; evento omitido"));
    }
    return;
  }
  reproducir(numero, nombre, tipo);
}

void despacharPendiente() {
  if (!pendiente || audioOcupado()) return;
  byte numero = audioPendiente;
  const char *nombre = nombrePendiente;
  pendiente = false;
  nombrePendiente = nullptr;
  reproducir(numero, nombre, tipoPendiente);
}

// Se utiliza tanto con el RTC como con el reloj simulado.
void procesarMinuto(int minuto) {
  for (byte i = 0; i < NUM_EVENTOS; i++) {
    const Evento &e = HORARIO[i];
    int principal = enMinutos(e.hora, e.minuto);
    if (e.preaviso && minuto == principal - PREAVISO_MIN) {
      Serial.print(F("[PREAVISO] "));
      Serial.println(e.nombre);
      solicitar(e.audioPreaviso, e.nombre, PREAVISO);
    }
    if (minuto == principal) {
      Serial.print(F("[ALARMA] "));
      Serial.println(e.nombre);
      solicitar(e.audio, e.nombre, ALARMA_PRINCIPAL);
    }
  }
}

void revisarReal() {
  if (modo != REAL || !rtcOK) return;
  DateTime f = rtc.now();
  uint32_t minutoUnico = f.unixtime() / 60UL;
  if (minutoUnico == ultimoMinutoRTC) return;
  ultimoMinutoRTC = minutoUnico;
  if (!diaEscolar(f)) return;
  procesarMinuto(enMinutos(f.hour(), f.minute()));
}

void iniciarSimulacion() {
  modo = SIMULACION;
  pendiente = false;
  minutoSim = INICIO_SIM;
  simulacionFinalizada = false;
  acumuladorSim = 0;
  ultimaActualizacionSim = millis();
  forzarLCD = true;
  Serial.println(F("[MODO] SIMULACION - 3 s/minuto"));
  Serial.print(F("[SIM] Hora inicial: "));
  imprimirHHMM(minutoSim);
  Serial.println();
}

void volverAReal() {
  modo = REAL;
  pendiente = false;
  if (rtcOK) ultimoMinutoRTC = rtc.now().unixtime() / 60UL;
  forzarLCD = true;
  Serial.println(F("[MODO] REAL - RTC DS3231"));
}

void cambiarModo() {
  if (audioOcupado() || pendiente) {
    Serial.println(F("[BOTON] Espera a que termine el audio"));
    return;
  }
  if (modo == REAL) iniciarSimulacion();
  else volverAReal();
}

void actualizarSimulacion() {
  if (modo != SIMULACION) return;
  unsigned long ahora = millis();
  unsigned long delta = ahora - ultimaActualizacionSim;
  ultimaActualizacionSim = ahora;

  if (minutoSim >= FIN_SIM) {
    if (!simulacionFinalizada && !audioOcupado() && !pendiente) {
      simulacionFinalizada = true;
      Serial.println(F("[SIM] Jornada terminada"));
    }
    return;
  }
  // El tiempo virtual se detiene mientras hay reproduccion.
  if (audioOcupado() || pendiente) return;

  acumuladorSim += delta;
  while (acumuladorSim >= MS_MINUTO_SIM && minutoSim < FIN_SIM) {
    acumuladorSim -= MS_MINUTO_SIM;
    minutoSim++;
    Serial.print(F("[SIM] "));
    imprimirHHMM(minutoSim);
    Serial.println();
    procesarMinuto(minutoSim);
    // Si comienza un audio, descartar avance acumulado para pausar.
    if (audioOcupado() || pendiente) {
      acumuladorSim = 0;
      break;
    }
  }
  // El mensaje de fin se imprime una vez, tras acabar el ultimo audio.
}

// Encuentra el siguiente aviso (preaviso o principal).
int proximoAviso(int desde) {
  int mejor = 1440;
  for (byte i = 0; i < NUM_EVENTOS; i++) {
    int principal = enMinutos(HORARIO[i].hora, HORARIO[i].minuto);
    if (principal > desde && principal < mejor) mejor = principal;
    int previo = principal - PREAVISO_MIN;
    if (HORARIO[i].preaviso && previo > desde && previo < mejor)
      mejor = previo;
  }
  return mejor == 1440 ? -1 : mejor;
}

int proximaPrincipal(int desde) {
  int mejor = 1440;
  byte indice = 255;
  for (byte i = 0; i < NUM_EVENTOS; i++) {
    int t = enMinutos(HORARIO[i].hora, HORARIO[i].minuto);
    if (t > desde && t < mejor) {
      mejor = t;
      indice = i;
    }
  }
  return indice == 255 ? -1 : (int)indice;
}

void pulsacionCorta() {
  if (audioOcupado() || pendiente) {
    Serial.println(F("[BOTON] Audio en curso"));
    return;
  }
  if (modo == REAL) {
    Serial.println(F("[BOTON] Prueba MP3"));
    reproducir(1, "Prueba de audio", PRUEBA_MANUAL);
    return;
  }
  int siguiente = proximoAviso(minutoSim);
  if (siguiente < 0) {
    Serial.println(F("[SIM] No quedan avisos"));
    return;
  }
  minutoSim = siguiente;
  acumuladorSim = 0;
  ultimaActualizacionSim = millis();
  Serial.print(F("[SIM] Salto a "));
  imprimirHHMM(minutoSim);
  Serial.println();
  procesarMinuto(minutoSim);
}

void pulsacionLarga() {
  if (audioOcupado() || pendiente) {
    Serial.println(F("[BOTON] Audio en curso"));
    return;
  }
  if (modo == SIMULACION) {
    int indice = proximaPrincipal(minutoSim);
    if (indice < 0) {
      Serial.println(F("[SIM] No quedan alarmas principales"));
      return;
    }
    // Saltar a la proxima alarma principal, omitiendo preavisos.
    const Evento &e = HORARIO[indice];
    minutoSim = enMinutos(e.hora, e.minuto);
    acumuladorSim = 0;
    ultimaActualizacionSim = millis();
    Serial.print(F("[SIM] Salto principal a "));
    imprimirHHMM(minutoSim);
    Serial.println();
    procesarMinuto(minutoSim);
    return;
  }
  if (!rtcOK) {
    Serial.println(F("[ERROR] RTC no disponible"));
    return;
  }
  DateTime ahora = rtc.now();
  uint32_t mejor = 0xFFFFFFFFUL;
  int indice = -1;
  for (byte d = 0; d <= 7; d++) {
    DateTime dia = ahora + TimeSpan(d, 0, 0, 0);
    if (!diaEscolar(dia)) continue;
    for (byte i = 0; i < NUM_EVENTOS; i++) {
      DateTime candidata(dia.year(), dia.month(), dia.day(),
                         HORARIO[i].hora, HORARIO[i].minuto, 0);
      uint32_t t = candidata.unixtime();
      if (t > ahora.unixtime() && t < mejor) {
        mejor = t;
        indice = i;
      }
    }
  }
  if (indice < 0) {
    Serial.println(F("[BOTON] Sin proxima alarma"));
    return;
  }
  Serial.print(F("[BOTON] Siguiente alarma: "));
  Serial.println(HORARIO[indice].nombre);
  reproducir(HORARIO[indice].audio, HORARIO[indice].nombre);
}

void revisarBoton() {
  bool lectura = digitalRead(PIN_BOTON);
  if (lectura != lecturaAnterior) cambioLectura = millis();
  if (millis() - cambioLectura >= REBOTE && lectura != estadoEstable) {
    estadoEstable = lectura;
    if (estadoEstable == LOW) {
      comienzoPulsacion = millis();
    } else {
      unsigned long duracion = millis() - comienzoPulsacion;
      if (duracion >= CAMBIO_MODO) cambiarModo();
      else if (duracion >= PULSACION_LARGA) pulsacionLarga();
      else pulsacionCorta();
    }
  }
  lecturaAnterior = lectura;
}

void setup() {
  Serial.begin(9600);
  pinMode(PIN_BOTON, INPUT_PULLUP);
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_BUZZER, OUTPUT);
  digitalWrite(PIN_LED, LOW);
  noTone(PIN_BUZZER);
  Serial.println(F("SMARTALARM EDU v3.4 - LCD SIN BUSY"));

  Wire.begin();
  // LCD y RTC comparten SDA=A4 y SCL=A5 (0x27 y 0x68).
  lcdOK = (lcd.begin(16, 2) == 0);
  if (lcdOK) {
    lcd.backlight();
    escribirLinea(0, "SMARTALARM EDU");
    escribirLinea(1, "INICIANDO...");
    Serial.println(F("[OK] LCD I2C 0x27"));
  } else Serial.println(F("[ERROR] LCD no inicializada"));

  rtcOK = rtc.begin();
  if (rtcOK && rtc.lostPower()) {
    Serial.println(F("[ERROR] RTC perdio hora; ajustar primero"));
    rtcOK = false;
  }
  if (rtcOK) {
    ultimoMinutoRTC = rtc.now().unixtime() / 60UL;
    Serial.println(F("[OK] RTC DS3231"));
  } else Serial.println(F("[ERROR] RTC no disponible"));

  mp3Serial.begin(9600);
  mp3OK = mp3.begin(mp3Serial);
  if (mp3OK) {
    mp3.volume(VOLUMEN);
    Serial.println(F("[OK] MP3 - Volumen 20/30"));
  } else Serial.println(F("[ERROR] MP3 no disponible"));

  Serial.println(F("Audio protegido por tiempo fijo de 13 s"));
  Serial.println(F("Modo inicial: REAL"));
  Serial.println(F("Corta: prueba / siguiente aviso"));
  Serial.println(F("2-5 s: siguiente alarma principal"));
  Serial.println(F("5+ s: cambiar modo"));
  ultimaActualizacionSim = millis();
}

void loop() {
  revisarBoton();
  if (modo == REAL) revisarReal();
  else actualizarSimulacion();
  despacharPendiente();
  actualizarLED();
  actualizarLCD();
}

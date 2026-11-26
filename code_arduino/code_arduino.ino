// ============================================================================
// 1. LIBRERÍAS (Herramientas externas que cargamos en el ESP32)
// ============================================================================
#include <WiFi.h>                 // Maneja la antena Wi-Fi del ESP32
#include <WiFiMulti.h>            // Permite guardar varias redes Wi-Fi y elegir la disponible
#include <ESPmDNS.h>              // Permite encontrar el ESP32 por nombre en la red local
#include <ArduinoOTA.h>           // Permite subir código nuevo por Wi-Fi (sin cable USB)
#include <Preferences.h>          // Guarda datos en la memoria interna permanente (NVS)
#include <Firebase_ESP_Client.h>  // Conecta el ESP32 con la base de datos de Google Firebase

// Librerías auxiliares obligatorias para autenticar y formatear datos en Firebase
#include <addons/TokenHelper.h>
#include <addons/RTDBHelper.h>

// ============================================================================
// 2. CREDENCIALES Y OBJETOS GLOBALES
// ============================================================================
#define API_KEY "AIzaSyD3GB3InbcRxH5bt6IohVKy-ia0dtRd6c8"
#define DATABASE_URL "https://cuidagota-default-rtdb.firebaseio.com"

FirebaseData fbdo;       // Objeto que transporta los paquetes de datos hacia/desde Firebase
FirebaseAuth auth;       // Maneja el inicio de sesión en Firebase
FirebaseConfig config;   // Guarda la configuración (URL y API Key)
bool signupOK = false;   // Bandera: pasa a 'true' solo si Firebase aceptó nuestra conexión

WiFiMulti wifiMulti;     // Administrador de múltiples redes Wi-Fi
Preferences preferences; // Administrador de memoria no volátil (no se borra al apagar)

// ============================================================================
// 3. VARIABLES DEL SENSOR DE CAUDAL (YF-S201) Y TEMPORIZADORES
// ============================================================================
const int SENSOR_PIN = 4;               // Cable amarillo de señal conectado al GPIO 4
volatile int pulsos = 0;                // Contador de vueltas de la turbina ('volatile' porque cambia en interrupciones)
volatile unsigned long ultimoPulso = 0; // Guarda el microsegundo exacto del último pulso válido
float factor_conversion = 7.5;          // Constante del fabricante: 7.5 pulsos/seg = 1 Litro/minuto
float volumenTotal = 0.0;               // Acumulador histórico total de litros consumidos

unsigned long tiempoAnterior = 0;
const long intervaloMedicion = 1000;      // Calcula el caudal cada 1000 ms (1 segundo)
unsigned long tiempoUltimoEnvio = 0;
const long intervaloEnvioFirebase = 4000; // Sube datos a la nube cada 4000 ms (4 segundos)

// ============================================================================
// 4. FUNCIÓN DE INTERRUPCIÓN (Se ejecuta al instante con cada pulso del sensor)
// ============================================================================
// IRAM_ATTR guarda esta función en la memoria RAM rápida del chip para máxima velocidad
void IRAM_ATTR contarPulsos() {
  unsigned long ahora = micros(); // Lee el reloj interno en microsegundos
 
  // FILTRO ANTI-RUIDO #1 (Debounce por hardware/tiempo):
  // Si pasaron menos de 5000 microsegundos (5 ms) desde el pulso anterior,
  // es una interferencia eléctrica (no agua real) y se ignora.
  if (ahora - ultimoPulso >= 5000) {
    pulsos++;            // Suma 1 pulso válido
    ultimoPulso = ahora; // Actualiza la marca de tiempo
  }
}

// ============================================================================
// 5. SETUP (Se ejecuta UNA SOLA VEZ al encender o reiniciar el ESP32)
// ============================================================================
void setup() {
  Serial.begin(9600); // Inicia comunicación con la PC a 9600 baudios
  delay(1000);        // Espera 1 segundo para estabilizar voltajes al encender
  Serial.println("\n--- Iniciando ESP32: Medidor Inteligente ---");

  // --- Paso 1: Configurar el pin del sensor y su interrupción ---
  // Usamos INPUT puro (sin resistencia pull-up interna) para no volverlo sensible al ruido
  pinMode(SENSOR_PIN, INPUT);
  // Cada vez que el voltaje en GPIO 4 suba de 0V a 3.3V (RISING), llama a contarPulsos()
  attachInterrupt(digitalPinToInterrupt(SENSOR_PIN), contarPulsos, RISING);

  // --- Paso 2: Recuperar litros guardados antes de un corte de luz ---
  preferences.begin("mediciones", false); // Abre el espacio "mediciones" en modo lectura/escritura
  volumenTotal = preferences.getFloat("totalLitros", 0.0); // Lee el último valor (o 0.0 si es nuevo)
  Serial.print("Volumen histórico recuperado de memoria: ");
  Serial.print(volumenTotal);
  Serial.println(" Litros.");

  // --- Paso 3: Conectar a cualquiera de las redes Wi-Fi registradas ---
  WiFi.mode(WIFI_STA); // Modo Estación (se conecta a un router, no crea una red)
  wifiMulti.addAP("Informatica2043", "Info20432025+");
  wifiMulti.addAP("BRRR BRRR PATAPIM", "12345678");
  wifiMulti.addAP("Ale Schatten", "agarazaza");

  Serial.print("Buscando redes y conectando...");
 
  // Intenta conectar durante máximo 15 segundos (30 intentos x 500 ms).
  // Si no hay Wi-Fi, sale del bucle para que el medidor igual funcione localmente.
  int intentos = 0;
  while (wifiMulti.run() != WL_CONNECTED && intentos < 30) {
    delay(500);
    Serial.print(".");
    intentos++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n¡Wi-Fi Conectado con éxito!");
    Serial.print("IP local: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\n⚠️ No se pudo conectar a ninguna red. Reintentando en el próximo ciclo...");
  }

  // --- Paso 4: Conectar con Google Firebase ---
  config.api_key = API_KEY;
  config.database_url = DATABASE_URL;
 
  // Inicia sesión anónima para obtener permiso de escritura en la base de datos
  if (Firebase.signUp(&config, &auth, "", "")) {
    Serial.println("Autenticación en Firebase exitosa.");
    signupOK = true;
  } else {
    Serial.printf("Error en Firebase: %s\n", config.signer.signupError.message.c_str());
  }
 
  Firebase.begin(&config, &auth);
  Firebase.reconnectWiFi(true); // Si se cae el Wi-Fi en medio de la expo, se reconecta solo

  // --- Paso 5: Activar actualización inalámbrica (OTA) ---
  ArduinoOTA.setHostname("esp32-medidor-agua");
  ArduinoOTA.begin();
  Serial.println("Sistema OTA listo y escuchando.");
}

// ============================================================================
// 6. LOOP (Se repite miles de veces por segundo de forma continua)
// ============================================================================
void loop() {
  // Mantiene vivo el Wi-Fi y escucha si queremos mandar código nuevo por aire (OTA)
  if (wifiMulti.run() == WL_CONNECTED) {
    ArduinoOTA.handle();
  }

  unsigned long tiempoActual = millis(); // Reloj interno en milisegundos desde que prendió

  // --- BLOQUE A: MEDICIÓN CADA 1 SEGUNDO EXACTO (Sin usar delay) ---
  if (tiempoActual - tiempoAnterior >= intervaloMedicion) {
    tiempoAnterior = tiempoActual;

    // Sección crítica: pausamos interrupciones un microsegundo para copiar el contador
    // sin riesgo de que entre un pulso justo en medio de la lectura y se pierda.
    noInterrupts();
    int pulsosMomento = pulsos;
    pulsos = 0; // Reiniciamos el contador para medir el próximo segundo
    interrupts();

    // Fórmula física del sensor YF-S201: Pulsos por segundo / 7.5 = Litros por minuto
    float caudalLmin = (pulsosMomento / factor_conversion);

    // FILTRO ANTI-RUIDO #2 (Filtro de rango físico):
    // Si el caudal es menor a 0.15 L/min (goteo fantasma/vibración) o mayor a 30 L/min
    // (imposible para este sensor), lo forzamos a 0.0.
    if (caudalLmin < 0.15 || caudalLmin > 30.0) {
      caudalLmin = 0.0;
    }

    // --- BLOQUE B: PROCESAMIENTO SOLO SI REALMENTE ESTÁ PASANDO AGUA ---
    if (caudalLmin > 0.0) {
      // Como medimos cada 1 segundo, dividimos L/min por 60 para saber cuántos litros pasaron en 1 seg
      float litrosEnEsteSegundo = (caudalLmin / 60.0);
      volumenTotal += litrosEnEsteSegundo;

      // Guardamos el nuevo acumulado en la memoria Flash permanente
      preferences.putFloat("totalLitros", volumenTotal);

      // Mostramos los valores en el Monitor Serie de la PC
      Serial.print("💧 Caudal: "); Serial.print(caudalLmin); Serial.print(" L/min | ");
      Serial.print("Total: "); Serial.print(volumenTotal); Serial.println(" Litros");

      // --- BLOQUE C: ENVÍO A FIREBASE CADA 4 SEGUNDOS ---
      if (signupOK && Firebase.ready() && (tiempoActual - tiempoUltimoEnvio >= intervaloEnvioFirebase)) {
        tiempoUltimoEnvio = tiempoActual;

        // Armamos un paquete de datos estructurado en formato JSON
        FirebaseJson json;
        json.set("caudal", caudalLmin);
        json.set("volumenTotal", volumenTotal);
        json.set("timestamp/.sv", "timestamp"); // Le pide a Firebase que ponga su hora oficial

        // pushJSON crea un registro histórico nuevo dentro de la carpeta "/lecturas"
        if (Firebase.RTDB.pushJSON(&fbdo, "/lecturas", &json)) {
          Serial.println("✅ Dato histórico enviado a Firebase correctamente.");
        } else {
          Serial.println("❌ Error enviando a Firebase: " + fbdo.errorReason());
        }
      }
    }
  }
}

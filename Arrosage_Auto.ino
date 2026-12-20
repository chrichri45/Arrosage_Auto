//******************************************************************************************************
// ********* Arrosage Automatique ESP32 via passerelle Google Sheets / Apps Script ********************
// ********* Gestion native Heure d'été / Heure d'hiver (POSIX TZ) - Quota manuel 15 min/jour *********
//******************************************************************************************************

#include <WiFi.h>
#include <HTTPClient.h>                  // Librairie :   HTTPClient
#include <WiFiClientSecure.h>            // Librairie :   WiFiClientSecure
#include <time.h>

// ==========================================
// CONFIGURATION MATÉRIELLE (GPIOs)
// ==========================================
#define RELAIS_ARROSAGE_GPIO 2    // Relais électrovanne / pompe
#define LED_TEMOIN_GPIO      22   // Voyant d'état local

// ==========================================
// CONFIGURATION WI-FI & GOOGLE SHEETS
// ==========================================
const char* ssid     = "XXXXXX";        // Renseigner votre nom de réseau WiFi
const char* password = "YYYYYY";        // Renseigner votre mot de passe WiFi


const char* SCRIPT_EXEC_URL = "YOUR GOOGLE SHEET URL /exec";        // Copier/coller l'URL de votre Google sheet
const char* SECRET_TOKEN    = "OUR SECRET TOKEN";                   // Renseigner le code secret de votre Google sheet


// ==========================================
// CONFIGURATION HEURE FRANCE (ÉTÉ / HIVER)
// ==========================================
const char* TZ_FRANCE   = "CET-1CEST,M3.5.0,M10.5.0/3";
const char* NTP_SERVER1 = "fr.pool.ntp.org";
const char* NTP_SERVER2 = "pool.ntp.org";

// ==========================================
// INTERVALLES & QUOTA MANUEL JOURNALIER
// ==========================================
const unsigned long POLL_INTERVAL_MS        = 5000;              // Interrogation du Sheet toutes les 5 s
const unsigned long WIFI_RETRY_MS           = 500;
const unsigned long MANUAL_DAILY_LIMIT_MS   = 15UL * 60UL * 1000UL; // 15 minutes max par jour (900 000 ms)

// ==========================================
// VARIABLES D'ÉTAT (Synchronisées avec le Sheet)
// ==========================================
bool timer1_enabled   = false;
int  timer1_start_min = 0;     // Minutes depuis 00:00 (ex: 11:15 -> 675)
int  timer1_delay     = 0;     // Durée en minutes

bool timer2_enabled   = false;
int  timer2_start_min = 0;
int  timer2_delay     = 0;

bool arrosage_manuel_sheet = false; // Valeur brute "Arrosage_ON_OFF" lue dans le Sheet

// ==========================================
// SUIVI DU QUOTA MANUEL JOURNALIER
// ==========================================
unsigned long manual_used_ms        = 0;
bool          manual_quota_exhausted  = false;
unsigned long last_manual_tick_ms     = 0;
int           last_day_key            = -1; // Format AAAAMMJJ pour détecter un nouveau jour

bool          etat_relais_actuel      = false;
unsigned long lastPollTime            = 0;

// ==========================================
// FONCTIONS UTILITAIRES DE PARSING JSON
// ==========================================

String urlEncode(const String& str) {
  String encoded = "";
  char buf[4];
  for (size_t i = 0; i < str.length(); i++) {
    uint8_t c = (uint8_t)str[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
      encoded += (char)c;
    } else if (c == ' ') {
      encoded += "%20";
    } else {
      snprintf(buf, sizeof(buf), "%%%02X", c);
      encoded += buf;
    }
  }
  return encoded;
}

String extractStringValue(const String& json, const String& key, const String& defaultVal) {
  String pattern = "\"" + key + "\"";
  int keyPos = json.indexOf(pattern);
  if (keyPos == -1) return defaultVal;

  int colonPos = json.indexOf(':', keyPos + pattern.length());
  if (colonPos == -1) return defaultVal;

  int firstQuote = json.indexOf('"', colonPos + 1);
  if (firstQuote == -1) return defaultVal;

  int secondQuote = json.indexOf('"', firstQuote + 1);
  if (secondQuote == -1) return defaultVal;

  String valStr = json.substring(firstQuote + 1, secondQuote);
  valStr.trim();
  return valStr;
}

int extractIntValue(const String& json, const String& key, int defaultVal) {
  String valStr = extractStringValue(json, key, "");
  if (valStr == "") return defaultVal;
  return valStr.toInt();
}

int parseTimeToMinutes(const String& timeStr, int defaultMinutes) {
  int colonPos = timeStr.indexOf(':');
  if (colonPos == -1) return defaultMinutes;

  int h = timeStr.substring(0, colonPos).toInt();
  int m = timeStr.substring(colonPos + 1).toInt();

  if (h < 0 || h > 23 || m < 0 || m > 59) return defaultMinutes;
  return (h * 60) + m;
}

// ==========================================
// SYNCHRONISATION GOOGLE SHEETS
// ==========================================

bool syncConfigFromSheet() {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  String url = String(SCRIPT_EXEC_URL) + "?token=" + urlEncode(SECRET_TOKEN);

  http.setTimeout(10000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  if (!http.begin(client, url)) {
    Serial.println(F("[HTTP] Erreur http.begin"));
    return false;
  }

  int httpCode = http.GET();
  if (httpCode == HTTP_CODE_OK) {
    String payload = http.getString();
    if (payload.indexOf("\"status\":\"ok\"") != -1 || payload.indexOf("\"status\": \"ok\"") != -1) {

      timer1_enabled        = (extractIntValue(payload, "Timer1", timer1_enabled ? 1 : 0) == 1);
      timer2_enabled        = (extractIntValue(payload, "Timer2", timer2_enabled ? 1 : 0) == 1);
      arrosage_manuel_sheet = (extractIntValue(payload, "Arrosage_ON_OFF", arrosage_manuel_sheet ? 1 : 0) == 1);

      String t1StartStr = extractStringValue(payload, "Timer1_start", "");
      if (t1StartStr != "") timer1_start_min = parseTimeToMinutes(t1StartStr, timer1_start_min);

      String t2StartStr = extractStringValue(payload, "Timer2_start", "");
      if (t2StartStr != "") timer2_start_min = parseTimeToMinutes(t2StartStr, timer2_start_min);

      timer1_delay = extractIntValue(payload, "Delay_Timer1", timer1_delay);
      timer2_delay = extractIntValue(payload, "Delay_Timer2", timer2_delay);

      if (timer1_delay < 0) timer1_delay = 0;
      if (timer1_delay > 240) timer1_delay = 240;
      if (timer2_delay < 0) timer2_delay = 0;
      if (timer2_delay > 240) timer2_delay = 240;

      Serial.printf("[SHEET] ManuelSheet=%d (QuotaEpuisé=%d) | T1=%d (%02d:%02d + %dmin) | T2=%d (%02d:%02d + %dmin)\n",
                    arrosage_manuel_sheet, manual_quota_exhausted,
                    timer1_enabled, timer1_start_min / 60, timer1_start_min % 60, timer1_delay,
                    timer2_enabled, timer2_start_min / 60, timer2_start_min % 60, timer2_delay);

      http.end();
      return true;
    } else {
      Serial.print(F("[SHEET] Réponse inattendue : "));
      Serial.println(payload);
    }
  } else {
    Serial.printf("[HTTP] Erreur lecture (%d) : %s\n", httpCode, http.errorToString(httpCode).c_str());
  }

  http.end();
  return false;
}

// ==========================================
// GESTION DE L'HEURE, QUOTA MANUEL & TIMERS
// ==========================================

void initTimeFrance() {
  Serial.println(F("[NTP] Synchronisation de l'heure (France CET/CEST)..."));
  configTzTime(TZ_FRANCE, NTP_SERVER1, NTP_SERVER2);

  struct tm timeinfo;
  int retry = 0;
  while (!getLocalTime(&timeinfo, 1000) && retry < 15) {
    Serial.print(".");
    retry++;
  }
  Serial.println();

  if (getLocalTime(&timeinfo)) {
    last_day_key = (timeinfo.tm_year + 1900) * 10000 + (timeinfo.tm_mon + 1) * 100 + timeinfo.tm_mday;
    Serial.printf("[NTP] Heure synchronisée : %02d/%02d/%04d %02d:%02d:%02d (Heure d'été : %s)\n",
                  timeinfo.tm_mday, timeinfo.tm_mon + 1, timeinfo.tm_year + 1900,
                  timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec,
                  timeinfo.tm_isdst > 0 ? "OUI" : "NON");
  } else {
    Serial.println(F("[NTP] Échec synchro initiale, l'ESP32 réessaiera en arrière-plan."));
  }
}

bool isTimeInWindow(int currentMin, int startMin, int durationMin) {
  if (durationMin <= 0) return false;
  int endMin = startMin + durationMin;

  if (endMin <= 1440) {
    return (currentMin >= startMin && currentMin < endMin);
  } else {
    int wrappedEndMin = endMin % 1440;
    return (currentMin >= startMin || currentMin < wrappedEndMin);
  }
}

// Met à jour le quota journalier du mode manuel et retourne l'état autorisé du mode manuel
bool updateManualQuotaAndGetState(const struct tm* timeinfo, bool timeValid, unsigned long now_ms) {
  // Réinitialisation journalière dès qu'une date valide change de jour (AAAAMMJJ)
  if (timeValid && timeinfo->tm_year >= 120) { // Année >= 2020
    int today_key = (timeinfo->tm_year + 1900) * 10000 + (timeinfo->tm_mon + 1) * 100 + timeinfo->tm_mday;
    if (last_day_key != -1 && today_key != last_day_key) {
      manual_used_ms = 0;
      manual_quota_exhausted = false;
      Serial.println(F("[QUOTA] Nouveau jour détecté : quota manuel de 15 min réinitialisé."));
    }
    last_day_key = today_key;
  }

  // Si le mode manuel est demandé dans le Sheet et que le quota n'est pas épuisé
  if (arrosage_manuel_sheet && !manual_quota_exhausted) {
    if (last_manual_tick_ms != 0) {
      unsigned long elapsed = now_ms - last_manual_tick_ms;
      manual_used_ms += elapsed;
    }
    last_manual_tick_ms = now_ms;

    if (manual_used_ms >= MANUAL_DAILY_LIMIT_MS) {
      manual_used_ms = MANUAL_DAILY_LIMIT_MS;
      manual_quota_exhausted = true;
      last_manual_tick_ms = 0;
      Serial.println(F("[QUOTA] Quota journalier manuel (15 min) atteint -> Mode manuel inhibé jusqu'à demain."));
      return false;
    }

    return true;
  } else {
    // Mode manuel inactif ou déjà épuisé pour aujourd'hui
    last_manual_tick_ms = 0;
    return false;
  }
}

void evaluateIrrigation() {
  unsigned long now_ms = millis();
  struct tm timeinfo;
  bool timeValid = getLocalTime(&timeinfo, 10);

  bool manual_active = updateManualQuotaAndGetState(&timeinfo, timeValid, now_ms);
  bool active_t1     = false;
  bool active_t2     = false;

  if (timeValid) {
    int current_min_of_day = (timeinfo.tm_hour * 60) + timeinfo.tm_min;

    if (timer1_enabled) {
      active_t1 = isTimeInWindow(current_min_of_day, timer1_start_min, timer1_delay);
    }
    if (timer2_enabled) {
      active_t2 = isTimeInWindow(current_min_of_day, timer2_start_min, timer2_delay);
    }
  } else {
    Serial.println(F("[WARN] Heure RTC non valide : timers suspendus (mode manuel sous quota reste actif)"));
  }

  bool nouvel_etat = manual_active || active_t1 || active_t2;

  if (nouvel_etat != etat_relais_actuel) {
    etat_relais_actuel = nouvel_etat;
    digitalWrite(RELAIS_ARROSAGE_GPIO, etat_relais_actuel ? HIGH : LOW);
    digitalWrite(LED_TEMOIN_GPIO,      etat_relais_actuel ? HIGH : LOW);

    unsigned long remaining_sec = (manual_used_ms < MANUAL_DAILY_LIMIT_MS)
                                    ? (MANUAL_DAILY_LIMIT_MS - manual_used_ms) / 1000UL
                                    : 0UL;

    Serial.printf("[ACTION] Arrosage %s (ManuelActif:%d, ResteQuotaManuel:%lus, T1:%d, T2:%d)\n",
                  etat_relais_actuel ? "ON" : "OFF",
                  manual_active, remaining_sec, active_t1, active_t2);
  }
}

// ==========================================
// CONNEXION WI-FI
// ==========================================

void connectWiFi() {
  Serial.print(F("[WIFI] Connexion à "));
  Serial.println(ssid);

  WiFi.mode(WIFI_STA);
  WiFi.begin(ssid, password);

  int retries = 0;
  while (WiFi.status() != WL_CONNECTED) {
    delay(WIFI_RETRY_MS);
    Serial.print(F("."));
    retries++;
    if (retries > 30) {
      Serial.println(F("\n[WIFI] Échec de connexion -> Redémarrage ESP32"));
      ESP.restart();
    }
  }

  Serial.println();
  Serial.print(F("[WIFI] Connecté ! IP : "));
  Serial.println(WiFi.localIP());
}

// ==========================================
// SETUP & LOOP
// ==========================================

void setup() {
  Serial.begin(115200);
  Serial.println(F("\n--- Démarrage Système Arrosage Automatique ---"));

  pinMode(RELAIS_ARROSAGE_GPIO, OUTPUT);
  pinMode(LED_TEMOIN_GPIO, OUTPUT);
  digitalWrite(RELAIS_ARROSAGE_GPIO, LOW);
  digitalWrite(LED_TEMOIN_GPIO, LOW);

  connectWiFi();
  initTimeFrance();

  syncConfigFromSheet();
  evaluateIrrigation();
  lastPollTime = millis();
}

void loop() {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println(F("[WIFI] Connexion perdue -> Tentative de reconnexion..."));
    connectWiFi();
  }

  unsigned long now = millis();
  if (now - lastPollTime >= POLL_INTERVAL_MS) {
    lastPollTime = now;
    syncConfigFromSheet();
  }

  evaluateIrrigation();
  delay(200);
}

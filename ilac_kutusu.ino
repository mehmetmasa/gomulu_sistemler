// Akilli Ilac Hatirlatici Kutu - ESP32
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <PubSubClient.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <RTClib.h>
#include <time.h>

// ---- 1) Kendi bilgilerin ----
const char* wifiAdi = "WIFI_NAME";
const char* wifiSifre = "WIFI_PASSWORD";
const char* mqttAdres = "127.0.0.1"; // IP ADDRESS

// Telegram bilgilerin
const char* telegramToken = "TELEGRAM_BOT_TOKEN";
const char* telegramChatId = "TELEGRAM_CHAT_TOKEN";

// ---- 2) Ayarlar ----
const int KACIRMA_SANIYE = 10;      // bu kadar saniye icinde alinmazsa kacirildi sayilir
int dozSaat[3] = {4, 14, 20};       // doz saatleri
int dozDakika[3] = {36, 0, 0};      // doz dakikaları

// ---- 3) Bacaklar ----
const int PIN_REED = 27;            // kapak sensoru
const int PIN_IR = 26;              // ilac sensoru
const int PIN_BUZZER = 25;
const int PIN_KIRMIZI = 16;
const int PIN_YESIL = 17;
const int PIN_MAVI = 18;

WiFiClient ag;
PubSubClient mqtt(ag);
Adafruit_SSD1306 ekran(128, 64, &Wire, -1);
RTC_DS3231 saat;
hw_timer_t* zamanlayici = NULL;

enum Durum { BEKLIYOR, UYARI };
Durum durum = BEKLIYOR;
int aktifDoz = -1;                  // su an calan doz (0, 1, 2)
int sonCalanGun[3] = {-1, -1, -1};  // her doz en son hangi gun caldi
bool sessiz = false;                // panelden susturuldu mu
bool kapakAcildi = false;           // uyari sirasinda kapak acildi mi
bool ilacGoruldu = false;           // uyari sirasinda bolmede ilac goruldu mu
bool gecBekliyor = false;           // kacirilan dozun gec alinmasi bekleniyor mu
bool gecIlacGoruldu = false;        // o sirada bolmede ilac goruldu mu
bool gecKapakAcildi = false;        // kacirildiktan sonra kapak acildi mi
char kacanDoz[8] = "";              // kacirilan dozun saati
unsigned long sonSaniye = 0;
unsigned long sonMqttDeneme = 0;

// Kesmeler sadece bayrak kaldirir, isi loop() yapar
volatile bool kapakKesmesi = false;
volatile bool sureDoldu = false;
void IRAM_ATTR kapakISR() { kapakKesmesi = true; }
void IRAM_ATTR zamanISR() { sureDoldu = true; }

bool kapakAcik() { return digitalRead(PIN_REED) == HIGH; }  // miknatis uzakta
bool ilacVar() { return digitalRead(PIN_IR) == LOW; }       // sensor cisim goruyor

void renk(bool kirmizi, bool yesil, bool mavi) {
  digitalWrite(PIN_KIRMIZI, kirmizi);
  digitalWrite(PIN_YESIL, yesil);
  digitalWrite(PIN_MAVI, mavi);
}

void ekranYaz(const char* ust, const char* alt) {
  ekran.clearDisplay();
  ekran.setTextSize(2);
  ekran.setCursor(0, 8);
  ekran.print(ust);
  ekran.setCursor(0, 36);
  ekran.print(alt);
  ekran.display();
}

void yayinla(const char* konu, const char* mesaj) {
  if (mqtt.connected()) mqtt.publish(konu, mesaj);
}

// Telegram Bot API'ye HTTPS ile mesaj gonderir, giderse true doner
bool telegramGonder(const String& mesaj) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("Telegram: WiFi yok");
    return false;
  }
  WiFiClientSecure istemci;
  istemci.setInsecure();            // baglanti sifreli, sunucu sertifikasi kontrol edilmiyor
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(5000);
  if (!http.begin(istemci, String("https://api.telegram.org/bot") + telegramToken + "/sendMessage")) return false;
  http.addHeader("Content-Type", "application/json");
  int kod = http.POST(String("{\"chat_id\":\"") + telegramChatId + "\",\"text\":\"" + mesaj + "\"}");
  Serial.print("Telegram cevap kodu: ");
  Serial.println(kod);              // 200 = gitti
  http.end();
  return kod == 200;
}

// Simdiki saatten sonraki ilk dozun sirasini bulur
int siradakiDoz(const DateTime& simdi) {
  int simdiDk = simdi.hour() * 60 + simdi.minute();
  int enIyi = 0;
  int enIyiFark = 24 * 60 + 1;
  for (int i = 0; i < 3; i++) {
    int fark = dozSaat[i] * 60 + dozDakika[i] - simdiDk;
    if (fark <= 0) fark += 24 * 60;
    if (fark < enIyiFark) { enIyiFark = fark; enIyi = i; }
  }
  return enIyi;
}

void uyariBaslat(int doz, const DateTime& simdi) {
  durum = UYARI;
  aktifDoz = doz;
  sonCalanGun[doz] = simdi.day();
  sessiz = false;
  kapakAcildi = false;
  ilacGoruldu = false;
  sureDoldu = false;
  gecBekliyor = false;              // yeni doz basladi, eski kacan dozu birak
  // Donanim zamanlayicisi: KACIRMA_SANIYE sonra zamanISR calisir
  timerWrite(zamanlayici, 0);
  timerAlarm(zamanlayici, (uint64_t)KACIRMA_SANIYE * 1000000ULL, false, 0);
  timerStart(zamanlayici);
}

void uyariBitir(const char* sonuc) {
  timerStop(zamanlayici);
  noTone(PIN_BUZZER);
  char olay[24];
  snprintf(olay, sizeof(olay), "%02d:%02d %s", dozSaat[aktifDoz], dozDakika[aktifDoz], sonuc);
  yayinla("ilackutusu/olay", olay);

  char dozYazi[8];
  snprintf(dozYazi, sizeof(dozYazi), "%02d:%02d", dozSaat[aktifDoz], dozDakika[aktifDoz]);
  durum = BEKLIYOR;
  aktifDoz = -1;

  // Doz kacirildiysa yakinina Telegram mesaji gonder
  if (strcmp(sonuc, "KACIRILDI") == 0) {
    // Bundan sonra ilacin gec alinip alinmadigini takip et
    strcpy(kacanDoz, dozYazi);
    gecIlacGoruldu = ilacVar();
    gecKapakAcildi = false;
    gecBekliyor = true;

    renk(false, true, false);
    telegramGonder(String("Dikkat! ") + dozYazi + " ilaç dozu alınmadı.");
  }
}

// Kacirilan doz sonradan alindiysa panele ve telefona bildirir
void gecAlmaKontrol(const DateTime& simdi) {
  if (ilacVar()) gecIlacGoruldu = true;
  if (kapakAcik()) gecKapakAcildi = true;
  if (gecIlacGoruldu && gecKapakAcildi && !ilacVar()) {
    gecBekliyor = false;
    char olay[24];
    snprintf(olay, sizeof(olay), "%s GEC ALINDI", kacanDoz);
    yayinla("ilackutusu/olay", olay);
    char alinma[8];
    snprintf(alinma, sizeof(alinma), "%02d:%02d", simdi.hour(), simdi.minute());
    telegramGonder(String(kacanDoz) + " ilaç dozu geç alındı. Alınma saati: " + alinma);
  }
}

// Panelden gelen mesajlar
void mesajGeldi(char* konu, byte* veri, unsigned int uzunluk) {
  String k = konu;
  String m = "";
  for (unsigned int i = 0; i < uzunluk; i++) m += (char)veri[i];

  if (k == "ilackutusu/ayar/sustur") sessiz = true;

  if (k == "ilackutusu/ayar/saat") {
    int y, a, g, s, d, sn;
    if (sscanf(m.c_str(), "%d-%d-%d %d:%d:%d", &y, &a, &g, &s, &d, &sn) == 6) {
      DateTime yeni(y, a, g, s, d, sn);
      long fark = (long)yeni.unixtime() - (long)saat.now().unixtime();
      if (fark > 2 || fark < -2) saat.adjust(yeni);
    }
  }

  for (int i = 0; i < 3; i++) {
    if (k == String("ilackutusu/ayar/doz") + (i + 1)) {
      int ikiNokta = m.indexOf(':');
      if (ikiNokta > 0) {
        int yeniSaat = m.substring(0, ikiNokta).toInt();
        int yeniDakika = m.substring(ikiNokta + 1).toInt();
        // Ayni saat tekrar gelirse (yeniden baglaninca) doz ikinci kez calmasin
        if (yeniSaat != dozSaat[i] || yeniDakika != dozDakika[i]) {
          dozSaat[i] = yeniSaat;
          dozDakika[i] = yeniDakika;
          sonCalanGun[i] = -1;
        }
      }
    }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_REED, INPUT_PULLUP);
  pinMode(PIN_IR, INPUT);
  pinMode(PIN_KIRMIZI, OUTPUT);
  pinMode(PIN_YESIL, OUTPUT);
  pinMode(PIN_MAVI, OUTPUT);
  renk(false, false, true);

  ekran.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  ekran.setTextColor(SSD1306_WHITE);
  ekranYaz("Basliyor", "WiFi...");
  saat.begin();

  // Wi-Fi: 20 saniye dener, baglanamazsa internetsiz devam eder
  WiFi.begin(wifiAdi, wifiSifre);
  unsigned long basla = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - basla < 20000) delay(500);

  // Internet varsa saati internetten alip saat modulune yazar (Turkiye: UTC+3)
  if (WiFi.status() == WL_CONNECTED) {
    configTime(3 * 3600, 0, "pool.ntp.org");
    struct tm t;
    if (getLocalTime(&t, 10000)) {
      saat.adjust(DateTime(t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec));
    }
  }

  mqtt.setServer(mqttAdres, 1883);
  mqtt.setCallback(mesajGeldi);
  mqtt.setSocketTimeout(2);

  // Kesme 1: kapak acilip kapaninca
  attachInterrupt(digitalPinToInterrupt(PIN_REED), kapakISR, CHANGE);

  // Kesme 2: donanim zamanlayicisi (saniyede 1.000.000 sayar), simdilik durdurulmus
  zamanlayici = timerBegin(1000000);
  timerStop(zamanlayici);
  timerAttachInterrupt(zamanlayici, &zamanISR);
}

void loop() {
  // MQTT baglantisi koptuysa 5 saniyede bir yeniden dener
  if (WiFi.status() == WL_CONNECTED && !mqtt.connected() && millis() - sonMqttDeneme > 5000) {
    sonMqttDeneme = millis();
    if (mqtt.connect("ilackutusu")) mqtt.subscribe("ilackutusu/ayar/#");
  }
  mqtt.loop();

  // Kapak kesmesi geldiyse durumu hemen panele bildir
  if (kapakKesmesi) {
    kapakKesmesi = false;
    if (gecBekliyor) gecKapakAcildi = true;  // Telegram gonderilirken acildiysa da kacmasin
    yayinla("ilackutusu/kapak", kapakAcik() ? "ACIK" : "KAPALI");
  }

  DateTime simdi = saat.now();

  if (durum == BEKLIYOR) {
    // Doz saati geldi mi?
    for (int i = 0; i < 3; i++) {
      if (simdi.hour() == dozSaat[i] && simdi.minute() == dozDakika[i] && sonCalanGun[i] != simdi.day()) {
        uyariBaslat(i, simdi);
        break;
      }
    }
    if (durum == BEKLIYOR && gecBekliyor) gecAlmaKontrol(simdi);
  } else {
    // Uyari suruyor: kapak acildi ve bolme bosaldiysa ilac alinmistir
    if (kapakAcik()) kapakAcildi = true;
    if (ilacVar()) ilacGoruldu = true;
    if (ilacGoruldu && kapakAcildi && !ilacVar()) {
      uyariBitir("ALINDI");
    } else if (sureDoldu) {
      sureDoldu = false;
      uyariBitir("KACIRILDI");
    }
  }

  // Isik: beklerken yesil, uyarida yanip sonen kirmizi
  if (durum == UYARI) renk((millis() / 500) % 2 == 0, false, false);
  else renk(false, true, false);

  // Saniyede bir: ses, ekran ve panel
  if (millis() - sonSaniye >= 1000) {
    sonSaniye = millis();

    if (durum == UYARI && !sessiz) tone(PIN_BUZZER, 2000, 200);

    int sira = siradakiDoz(simdi);
    char ust[12];
    char alt[12];
    char siradaki[8];
    snprintf(ust, sizeof(ust), "%02d:%02d:%02d", simdi.hour(), simdi.minute(), simdi.second());
    snprintf(siradaki, sizeof(siradaki), "%02d:%02d", dozSaat[sira], dozDakika[sira]);
    if (durum == UYARI) snprintf(alt, sizeof(alt), "ILAC AL!");
    else snprintf(alt, sizeof(alt), "Doz %s", siradaki);
    ekranYaz(ust, alt);

    char dozlar[24];
    snprintf(dozlar, sizeof(dozlar), "%02d:%02d %02d:%02d %02d:%02d",
             dozSaat[0], dozDakika[0], dozSaat[1], dozDakika[1], dozSaat[2], dozDakika[2]);

    yayinla("ilackutusu/kapak", kapakAcik() ? "ACIK" : "KAPALI");
    yayinla("ilackutusu/ilac", ilacVar() ? "VAR" : "YOK");
    yayinla("ilackutusu/durum", durum == UYARI ? "UYARI" : "BEKLIYOR");
    yayinla("ilackutusu/siradaki", siradaki);
    yayinla("ilackutusu/dozlar", dozlar);
  }
}

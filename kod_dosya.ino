#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <RTClib.h>
#include <LiquidCrystal_I2C.h>
#include <Keypad.h>

// ---------- Pinler ----------
#define RTC_SDA    D4
#define RTC_SCL    D5      // hata verirse: #define RTC_SCL SCK
#define BUZZER_PIN D12

// ---------- Wi-Fi ----------
#define WIFI_SSID  ""          // boş bırakırsan kutu kendi Wi-Fi ağını açar
#define WIFI_SIFRE ""
#define AP_ADI     "IlacKutusu"
#define AP_SIFRE   "12345678"  // en az 8 karakter

// ---------- Telefona anlık bildirim (ntfy.sh) ----------
// Telefona "ntfy" uygulamasını kur ve bu konuya abone ol. Konu adını TAHMİN EDİLEMEZ yap!
#define NTFY_KONU  "ilac-kutusu-CHANGEME"
// Hangi olaylarda bildirim gitsin: {ilaç zamanı, alındı, ertelendi, kaçırıldı}
const bool NTFY_OLAY[4] = {true, true, false, true};

const byte SATIR = 4;
const byte SUTUN = 3;
char tuslar[SATIR][SUTUN] = {
  {'1', '2', '3'},
  {'4', '5', '6'},
  {'7', '8', '9'},
  {'*', '0', '#'}
};
// 3x4 membran keypad ucları (soldan sağa 1-7):
//   uç1=Sütun2  uç2=Satır1  uç3=Sütun1  uç4=Satır4  uç5=Sütun3  uç6=Satır3  uç7=Satır2
// Kart pinleri: uç1=D0, uç2=D1, uç3=D8, uç4=D9, uç5=D15, uç6=D14, uç7=D13
byte satirPin[SATIR] = {D0, D1, D8, D9};     // Satır1..Satır4
byte sutunPin[SUTUN] = {D15, D14, D13};      // Sütun1..Sütun3
Keypad klavye = Keypad(makeKeymap(tuslar), satirPin, sutunPin, SATIR, SUTUN);

RTC_DS3231 rtc;
LiquidCrystal_I2C* lcd = nullptr;
WebServer server(80);

// ---------- Alarm verisi ----------
const uint8_t BOLME     = 3;
const uint8_t MAXALARM  = 9;
const uint8_t EE_ADRES  = 0x57;   // AT24C32
const uint8_t EE_MAGIC  = 0xA8;   // MAXALARM değişince eski veri geçersiz olsun diye 0xA8
bool eeVar = false;

uint8_t adet[BOLME];
uint8_t saat[BOLME][MAXALARM];
uint8_t dak [BOLME][MAXALARM];

// ---------- Durum makinesi ----------
enum Durum { ANA, MENU, B_ADET, B_SAAT, S_SAAT, S_TARIH };
Durum durum = ANA;

uint8_t secBolme = 0, alarmIdx = 0, yeniAdet = 0;
uint8_t gecSaat = 0, gecDak = 0;
char gir[10] = "";
uint8_t girUz = 0;

const char* mesaj = nullptr;
unsigned long mesajBitis = 0;

DateTime simdi;
unsigned long sonOku = 0;
int sonSaniye = -1;
bool yenile = true;

// ---------- Uyarı ----------
uint8_t bekleyen = 0;                 // bit c = c. bölmenin alarmı bekliyor
unsigned long basla[BOLME] = {0, 0, 0};
uint32_t ertele[BOLME] = {0, 0, 0};   // erteleme bitiş zamanı (unix)
unsigned long testBitis = 0;
const unsigned long SUSTUR_MS = 180000UL;   // 3 dk içinde alınmazsa "kaçırıldı"

// ---------- Web olay kaydı ----------
// tur: 0 = ilaç zamanı, 1 = alındı, 2 = ertelendi, 3 = kaçırıldı
struct Olay { uint32_t id; uint8_t sa; uint8_t dk; uint8_t bolme; uint8_t tur; };
Olay olaylar[10];
uint32_t olayId = 0;
bool wifiAp = false;
unsigned long sonWifiDene = 0;

// ---------- ntfy.sh ile telefona bildirim (ayrı görevde, ana döngüyü bekletmez) ----------
struct Bil { char baslik[32]; char metin[96]; };

void bildirimGorevi(void* p) {
  Bil* b = (Bil*)p;
  WiFiClientSecure istemci;
  istemci.setInsecure();
  HTTPClient http;
  http.setTimeout(5000);
  if (http.begin(istemci, "https://ntfy.sh/" NTFY_KONU)) {
    http.addHeader("Title", b->baslik);        // başlıkta Türkçe harf kullanma
    http.addHeader("Priority", "high");
    http.addHeader("Tags", "pill");
    int kod = http.POST((uint8_t*)b->metin, strlen(b->metin));
    Serial.printf("ntfy yanit kodu: %d\n", kod);
    http.end();
  }
  delete b;
  vTaskDelete(NULL);
}

void telefonaBildir(const char* baslik, const char* metin) {
  if (wifiAp || WiFi.status() != WL_CONNECTED) return;   // internet yoksa gönderme
  Bil* b = new Bil;
  strlcpy(b->baslik, baslik, sizeof(b->baslik));
  strlcpy(b->metin, metin, sizeof(b->metin));
  if (xTaskCreate(bildirimGorevi, "ntfy", 10240, b, 1, NULL) != pdPASS) delete b;
}

const char* NTFY_BASLIK[4] = {"Ilac zamani", "Ilac alindi", "Ilac ertelendi", "Ilac kacirildi"};
const char* NTFY_METIN[4]  = {"ilaç zamanı", "ilaç alındı", "5 dk ertelendi", "ilaç KAÇIRILDI"};

void olayEkle(uint8_t tur, uint8_t bolme) {
  olayId++;
  Olay o = { olayId, (uint8_t)simdi.hour(), (uint8_t)simdi.minute(), bolme, tur };
  olaylar[olayId % 10] = o;
  if (NTFY_OLAY[tur]) {
    char m[96];
    snprintf(m, sizeof(m), "Bölme %u - %s (%02u:%02u)", bolme, NTFY_METIN[tur], o.sa, o.dk);
    telefonaBildir(NTFY_BASLIK[tur], m);
  }
}

// ============================================================
//  Web sayfası (HTML)
// ============================================================
const char SAYFA[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="tr"><head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>İlaç Kutusu</title>
<style>
:root{color-scheme:light dark;--bg:#f6f5f1;--fg:#1f1f1c;--card:#fff;--mut:#6b6a65;--line:#dcdad2;--ok:#0f6e56;--okbg:#e1f5ee;--warn:#993c1d;--warnbg:#faece7}
@media(prefers-color-scheme:dark){:root{--bg:#1a1a18;--fg:#eeede8;--card:#262624;--mut:#a3a29b;--line:#3b3b38;--ok:#5dcaa5;--okbg:#04342c;--warn:#f0997b;--warnbg:#4a1b0c}}
*{box-sizing:border-box}
body{margin:0 auto;padding:16px;max-width:560px;font-family:system-ui,-apple-system,Segoe UI,sans-serif;background:var(--bg);color:var(--fg)}
h1{font-size:20px;margin:0 0 2px}
.alt{color:var(--mut);font-size:14px;margin-bottom:14px;display:flex;justify-content:space-between}
.durum{font-size:18px;font-weight:600;padding:16px;border-radius:12px;margin-bottom:12px;background:var(--okbg);color:var(--ok)}
.durum.uyari{background:var(--warnbg);color:var(--warn);animation:yan 1s infinite}
@keyframes yan{50%{opacity:.55}}
.izgara{display:grid;grid-template-columns:repeat(3,1fr);gap:8px;margin-bottom:12px}
.b{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:10px;font-size:13px;color:var(--mut)}
.b b{display:block;color:var(--fg);font-size:15px;margin-bottom:4px}
.b.bekle{border-color:var(--warn);background:var(--warnbg)}
.kart{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:12px 14px;margin-bottom:12px}
.kart h2{font-size:15px;margin:0 0 8px}
ul{list-style:none;margin:0;padding:0;font-size:14px}
li{padding:6px 0;border-top:1px solid var(--line)}
li:first-child{border-top:0}
li.k0,li.k3{color:var(--warn);font-weight:600}
li.k1{color:var(--ok)}
button{width:100%;padding:12px;font-size:15px;border-radius:10px;border:1px solid var(--line);background:var(--card);color:var(--fg)}
</style></head><body>
<h1>İlaç Kutusu</h1>
<div class="alt"><span id="tarih">--</span><span id="saat">--:--:--</span><span id="bag">...</span></div>
<div id="durum" class="durum">Bağlanıyor...</div>
<div class="izgara" id="bolmeler"></div>
<div class="kart"><h2>Son olaylar</h2><ul id="olaylar"><li>Henüz olay yok</li></ul></div>
<button id="ac">Ses ve bildirimleri aç</button>
<script>
const K=["İLAÇ ZAMANI","Alındı","Ertelendi","Kaçırıldı"];
const $=id=>document.getElementById(id);
let sonId=-1,ses=null;
function bip(){try{ses=ses||new(window.AudioContext||window.webkitAudioContext)();const o=ses.createOscillator(),g=ses.createGain();o.connect(g);g.connect(ses.destination);o.frequency.value=880;g.gain.value=.15;o.start();o.stop(ses.currentTime+.35);}catch(e){}}
function bildir(b,m){if("Notification"in window&&Notification.permission==="granted"){try{new Notification(b,{body:m});}catch(e){}}}
$("ac").onclick=()=>{bip();if("Notification"in window)Notification.requestPermission();$("ac").textContent="Bildirimler açık";};
async function yenile(){
  try{
    const d=await(await fetch("/durum",{cache:"no-store"})).json();
    $("saat").textContent=d.zaman;$("tarih").textContent=d.tarih;$("bag").textContent="Bağlı";
    const bk=d.bekleyen.map((v,i)=>v?i+1:0).filter(Boolean);
    const dr=$("durum");
    if(bk.length){dr.className="durum uyari";dr.textContent="İlaç zamanı: Bölme "+bk.join(", ");document.title="⚠ İLAÇ ZAMANI";}
    else{dr.className="durum";dr.textContent="Şu an bekleyen ilaç yok";document.title="İlaç Kutusu";}
    $("bolmeler").innerHTML=d.alarm.map((a,i)=>'<div class="b'+(d.bekleyen[i]?' bekle':'')+'"><b>Bölme '+(i+1)+'</b>'+(a.length?a.join(" · "):"alarm yok")+'</div>').join("");
    const ol=d.olay;
    if(sonId<0){sonId=ol.length?ol[ol.length-1].id:0;}
    else{ol.filter(o=>o.id>sonId).forEach(o=>{sonId=o.id;bildir(K[o.k],"Bölme "+o.b+" · "+o.t);if(o.k==0||o.k==3)bip();});}
    $("olaylar").innerHTML=ol.slice().reverse().map(o=>'<li class="k'+o.k+'"><b>'+o.t+'</b> · Bölme '+o.b+' · '+K[o.k]+'</li>').join("")||"<li>Henüz olay yok</li>";
  }catch(e){$("bag").textContent="Bağlantı yok";}
}
yenile();setInterval(yenile,1000);
</script></body></html>)HTML";

void sayfaGonder() {
  server.send_P(200, "text/html; charset=utf-8", SAYFA);
}

void jsonGonder() {
  String j;
  j.reserve(1000);
  char b[64];

  snprintf(b, sizeof(b), "%02d:%02d:%02d", simdi.hour(), simdi.minute(), simdi.second());
  j += "{\"zaman\":\""; j += b; j += "\",";
  snprintf(b, sizeof(b), "%02d/%02d/%04d", simdi.day(), simdi.month(), simdi.year());
  j += "\"tarih\":\""; j += b; j += "\",\"bekleyen\":[";
  for (uint8_t c = 0; c < BOLME; c++) {
    j += (bekleyen & (1 << c)) ? "1" : "0";
    if (c < BOLME - 1) j += ",";
  }
  j += "],\"alarm\":[";
  for (uint8_t c = 0; c < BOLME; c++) {
    j += "[";
    for (uint8_t k = 0; k < adet[c]; k++) {
      snprintf(b, sizeof(b), "\"%02u:%02u\"", saat[c][k], dak[c][k]);
      j += b;
      if (k < adet[c] - 1) j += ",";
    }
    j += "]";
    if (c < BOLME - 1) j += ",";
  }
  j += "],\"olay\":[";
  uint32_t bas = (olayId > 10) ? olayId - 9 : 1;
  bool ilk = true;
  for (uint32_t id = bas; id <= olayId; id++) {
    const Olay& o = olaylar[id % 10];
    if (!ilk) j += ",";
    ilk = false;
    snprintf(b, sizeof(b), "{\"id\":%u,\"t\":\"%02u:%02u\",\"b\":%u,\"k\":%u}",
             (unsigned)o.id, o.sa, o.dk, o.bolme, o.tur);
    j += b;
  }
  j += "]}";

  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

String wifiBaslat() {
  if (strlen(WIFI_SSID) > 0) {
    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_SIFRE);
    unsigned long t = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - t < 10000) delay(250);
    if (WiFi.status() == WL_CONNECTED) {
      wifiAp = false;
      return WiFi.localIP().toString();
    }
    Serial.println("Wi-Fi'ye baglanilamadi, kendi aginizi aciyorum.");
  }
  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_ADI, AP_SIFRE);
  wifiAp = true;
  return WiFi.softAPIP().toString();
}

// ============================================================
//  I2C / EEPROM
// ============================================================
bool cihazVar(TwoWire& bus, uint8_t adres) {
  bus.beginTransmission(adres);
  return bus.endTransmission() == 0;
}

void i2cTara(TwoWire& bus, const char* ad) {
  Serial.print(ad);
  Serial.println(" taraniyor...");
  int n = 0;
  for (uint8_t a = 1; a < 127; a++) {
    if (cihazVar(bus, a)) {
      Serial.print("  Bulundu: 0x");
      if (a < 16) Serial.print('0');
      Serial.println(a, HEX);
      n++;
    }
  }
  if (n == 0) Serial.println("  Hic cihaz yok! Kablolari kontrol et.");
}

uint8_t lcdAdresiBul() {
  for (uint8_t a = 0x20; a <= 0x27; a++) if (cihazVar(Wire, a)) return a;
  for (uint8_t a = 0x38; a <= 0x3F; a++) if (cihazVar(Wire, a)) return a;
  return 0;
}

void eeYaz(uint16_t adr, uint8_t v) {
  Wire1.beginTransmission(EE_ADRES);
  Wire1.write((uint8_t)(adr >> 8));
  Wire1.write((uint8_t)(adr & 0xFF));
  Wire1.write(v);
  Wire1.endTransmission();
  delay(8);                         // yazma süresi
}

uint8_t eeOku(uint16_t adr) {
  Wire1.beginTransmission(EE_ADRES);
  Wire1.write((uint8_t)(adr >> 8));
  Wire1.write((uint8_t)(adr & 0xFF));
  Wire1.endTransmission(false);
  Wire1.requestFrom((int)EE_ADRES, 1);
  return Wire1.available() ? Wire1.read() : 0xFF;
}

uint16_t bolmeTaban(uint8_t c) { return 1 + c * (1 + MAXALARM * 2); }

void alarmKaydet() {
  if (!eeVar) return;
  eeYaz(0, EE_MAGIC);
  for (uint8_t c = 0; c < BOLME; c++) {
    uint16_t t = bolmeTaban(c);
    eeYaz(t, adet[c]);
    for (uint8_t j = 0; j < MAXALARM; j++) {
      eeYaz(t + 1 + j * 2,     saat[c][j]);
      eeYaz(t + 1 + j * 2 + 1, dak[c][j]);
    }
  }
  Serial.println("Alarmlar EEPROM'a kaydedildi.");
}

void alarmYukle() {
  memset(adet, 0, sizeof(adet));
  memset(saat, 0, sizeof(saat));
  memset(dak,  0, sizeof(dak));
  if (!eeVar) return;

  if (eeOku(0) != EE_MAGIC) {       // ilk kullanım
    alarmKaydet();
    return;
  }
  for (uint8_t c = 0; c < BOLME; c++) {
    uint16_t t = bolmeTaban(c);
    uint8_t n = eeOku(t);
    adet[c] = (n <= MAXALARM) ? n : 0;
    for (uint8_t j = 0; j < MAXALARM; j++) {
      uint8_t h = eeOku(t + 1 + j * 2);
      uint8_t m = eeOku(t + 1 + j * 2 + 1);
      saat[c][j] = (h < 24) ? h : 0;
      dak [c][j] = (m < 60) ? m : 0;
    }
  }
}

// ============================================================
//  LCD yardımcıları
// ============================================================
void satirYaz(uint8_t satir, const char* metin) {
  if (!lcd) return;
  char tampon[21];
  snprintf(tampon, sizeof(tampon), "%-20s", metin);
  lcd->setCursor(0, satir);
  lcd->print(tampon);
}

void girisTemizle() { girUz = 0; gir[0] = '\0'; }

void fmtSaat(char* o) {
  char d[5] = "____";
  for (uint8_t i = 0; i < girUz && i < 4; i++) d[i] = gir[i];
  snprintf(o, 24, "  %c%c:%c%c", d[0], d[1], d[2], d[3]);
}

void fmtTarih(char* o) {
  char d[9] = "________";
  for (uint8_t i = 0; i < girUz && i < 8; i++) d[i] = gir[i];
  snprintf(o, 24, "  %c%c/%c%c/%c%c%c%c", d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
}

void mesajVer(const char* m) {
  mesaj = m;
  mesajBitis = millis() + 1500;
}

// ============================================================
//  Alarm mantığı
// ============================================================
int ilkBekleyen() {
  for (uint8_t c = 0; c < BOLME; c++) if (bekleyen & (1 << c)) return c;
  return -1;
}

void alarmKontrol() {
  // Dakika değişince eşleşen alarmları tetikle
  static int sonDak = -1;
  if (simdi.minute() != sonDak) {
    sonDak = simdi.minute();
    for (uint8_t c = 0; c < BOLME; c++) {
      for (uint8_t j = 0; j < adet[c]; j++) {
        if (saat[c][j] == simdi.hour() && dak[c][j] == simdi.minute()) {
          bekleyen |= (1 << c);
          basla[c] = millis();
          olayEkle(0, c + 1);
          Serial.printf("ILAC ZAMANI: Bolme %u (%02u:%02u)\n", c + 1, saat[c][j], dak[c][j]);
          yenile = true;
        }
      }
    }
  }

  // Ertelemesi biten alarmları tekrar çaldır
  for (uint8_t c = 0; c < BOLME; c++) {
    if (ertele[c] && simdi.unixtime() >= ertele[c]) {
      ertele[c] = 0;
      bekleyen |= (1 << c);
      basla[c] = millis();
      olayEkle(0, c + 1);
      Serial.printf("Erteleme bitti: Bolme %u\n", c + 1);
      yenile = true;
    }
  }

  // Uzun süre alınmayanları kaçırıldı say
  for (uint8_t c = 0; c < BOLME; c++) {
    if ((bekleyen & (1 << c)) && millis() - basla[c] > SUSTUR_MS) {
      bekleyen &= ~(1 << c);
      olayEkle(3, c + 1);
      Serial.printf("KACIRILDI: Bolme %u\n", c + 1);
      yenile = true;
    }
  }
}

void buzzerGuncelle() {
  bool ac = false;
  if (millis() < testBitis) {
    ac = true;
  } else if (bekleyen) {
    int c = ilkBekleyen();
    unsigned long k = c + 1;                  // bip sayısı
    unsigned long periyot = k * 400UL + 1200UL;
    unsigned long faz = (millis() - basla[c]) % periyot;
    ac = (faz < k * 4000UL) && ((faz % 400UL) < 200UL);
  }
  digitalWrite(BUZZER_PIN, ac ? HIGH : LOW);
}

// ============================================================
//  Tuş işleme
// ============================================================
bool rakamMi(char k) { return k >= '0' && k <= '9'; }

void ekle(char k, uint8_t maxUz) {
  if (girUz < maxUz) { gir[girUz++] = k; gir[girUz] = '\0'; }
}

void tusIsle(char k) {
  Serial.print("Tus: ");
  Serial.println(k);
  yenile = true;

  // --- Alarm çalıyorsa tuşlar sadece onay / erteleme ---
  if (bekleyen) {
    int c = ilkBekleyen();
    if (k == '#') {
      bekleyen &= ~(1 << c);
      olayEkle(1, c + 1);
      Serial.printf("ALINDI: Bolme %u (%02d:%02d)\n", c + 1, simdi.hour(), simdi.minute());
    } else if (k == '*') {
      bekleyen &= ~(1 << c);
      ertele[c] = simdi.unixtime() + 300;
      olayEkle(2, c + 1);
      Serial.printf("ERTELENDI (5 dk): Bolme %u\n", c + 1);
    }
    if (!bekleyen) { durum = ANA; girisTemizle(); }
    return;
  }

  switch (durum) {
    case ANA:
      if (k == '*') durum = MENU;
      break;

    case MENU:
      if (k == '1' || k == '2' || k == '3') {
        secBolme = k - '1';
        girisTemizle();
        durum = B_ADET;
      } else if (k == '4') {
        girisTemizle();
        durum = S_SAAT;
      } else if (k == '5') {
        testBitis = millis() + 600;
      } else if (k == '*') {
        durum = ANA;
      }
      break;

    case B_ADET:
      if (rakamMi(k)) {
        girisTemizle();
        ekle(k, 1);
      } else if (k == '#' && girUz == 1) {
        uint8_t n = gir[0] - '0';
        if (n > MAXALARM) {
          mesajVer("En fazla 9 alarm!");
          girisTemizle();
        } else if (n == 0) {
          adet[secBolme] = 0;
          alarmKaydet();
          mesajVer("Bolme kapatildi");
          durum = ANA;
        } else {
          yeniAdet = n;
          alarmIdx = 0;
          girisTemizle();
          durum = B_SAAT;
        }
      } else if (k == '*') {
        if (girUz) girisTemizle(); else durum = MENU;
      }
      break;

    case B_SAAT:
      if (rakamMi(k)) {
        ekle(k, 4);
      } else if (k == '#' && girUz == 4) {
        uint8_t h = (gir[0] - '0') * 10 + (gir[1] - '0');
        uint8_t m = (gir[2] - '0') * 10 + (gir[3] - '0');
        if (h > 23 || m > 59) {
          mesajVer("Gecersiz saat!");
          girisTemizle();
        } else {
          saat[secBolme][alarmIdx] = h;
          dak [secBolme][alarmIdx] = m;
          alarmIdx++;
          girisTemizle();
          if (alarmIdx >= yeniAdet) {
            adet[secBolme] = yeniAdet;
            alarmKaydet();
            mesajVer("Kaydedildi");
            durum = ANA;
          }
        }
      } else if (k == '*') {
        if (girUz) girisTemizle(); else durum = MENU;
      }
      break;

    case S_SAAT:
      if (rakamMi(k)) {
        ekle(k, 4);
      } else if (k == '#' && girUz == 4) {
        uint8_t h = (gir[0] - '0') * 10 + (gir[1] - '0');
        uint8_t m = (gir[2] - '0') * 10 + (gir[3] - '0');
        if (h > 23 || m > 59) {
          mesajVer("Gecersiz saat!");
          girisTemizle();
        } else {
          gecSaat = h;
          gecDak = m;
          girisTemizle();
          durum = S_TARIH;
        }
      } else if (k == '*') {
        if (girUz) girisTemizle(); else durum = MENU;
      }
      break;

    case S_TARIH:
      if (rakamMi(k)) {
        ekle(k, 8);
      } else if (k == '#' && girUz == 8) {
        int g  = (gir[0] - '0') * 10 + (gir[1] - '0');
        int ay = (gir[2] - '0') * 10 + (gir[3] - '0');
        int y  = (gir[4] - '0') * 1000 + (gir[5] - '0') * 100 +
                 (gir[6] - '0') * 10 + (gir[7] - '0');
        if (g < 1 || g > 31 || ay < 1 || ay > 12 || y < 2020 || y > 2099) {
          mesajVer("Gecersiz tarih!");
          girisTemizle();
        } else {
          rtc.adjust(DateTime(y, ay, g, gecSaat, gecDak, 0));
          Serial.println("Saat/tarih ayarlandi.");
          mesajVer("Saat ayarlandi");
          girisTemizle();
          durum = ANA;
        }
      } else if (k == '*') {
        if (girUz) girisTemizle(); else durum = MENU;
      }
      break;
  }
}

// ============================================================
//  Ekran
// ============================================================
void ekranCiz() {
  char s[28], f[28];

  // ---- Alarm ekranı (öncelikli) ----
  if (bekleyen) {
    int c = ilkBekleyen();
    int diger = __builtin_popcount(bekleyen) - 1;
    satirYaz(0, "!! ILAC ZAMANI !!");
    if (diger > 0) snprintf(s, sizeof(s), "Bolme: %d (+%d)", c + 1, diger);
    else           snprintf(s, sizeof(s), "Bolme: %d", c + 1);
    satirYaz(1, s);
    snprintf(s, sizeof(s), "Saat: %02d:%02d", simdi.hour(), simdi.minute());
    satirYaz(2, s);
    satirYaz(3, "#=Aldim *=Ertele 5dk");
    return;
  }

  switch (durum) {
    case ANA: {
      snprintf(s, sizeof(s), "%02d:%02d:%02d  %02d/%02d/%04d",
               simdi.hour(), simdi.minute(), simdi.second(),
               simdi.day(), simdi.month(), simdi.year());
      satirYaz(0, s);

      // Sıradaki alarm
      int nowMin = simdi.hour() * 60 + simdi.minute();
      int en = 100000, enC = 0, enT = 0;
      for (uint8_t c = 0; c < BOLME; c++) {
        for (uint8_t j = 0; j < adet[c]; j++) {
          int t = saat[c][j] * 60 + dak[c][j];
          int d = (t - nowMin - 1 + 1440) % 1440 + 1;
          if (d < en) { en = d; enC = c; enT = t; }
        }
      }
      if (en == 100000) snprintf(s, sizeof(s), "Alarm yok");
      else snprintf(s, sizeof(s), "Sirada: B%d %02d:%02d", enC + 1, enT / 60, enT % 60);
      satirYaz(1, s);

      snprintf(s, sizeof(s), "B1:%u  B2:%u  B3:%u", adet[0], adet[1], adet[2]);
      satirYaz(2, s);

      if (mesaj && millis() < mesajBitis) satirYaz(3, mesaj);
      else { mesaj = nullptr; satirYaz(3, eeVar ? "*=Menu" : "EEPROM yok! *=Menu"); }
      break;
    }

    case MENU:
      satirYaz(0, "--- MENU ---");
      satirYaz(1, "1-3: Bolme ayari");
      satirYaz(2, "4:Saat/Tarih 5:Buzzer");
      satirYaz(3, "*=Geri");
      break;

    case B_ADET:
      snprintf(s, sizeof(s), "Bolme %u ayari", secBolme + 1);
      satirYaz(0, s);
      snprintf(s, sizeof(s), "Alarm sayisi (0-%u):", MAXALARM);
      satirYaz(1, s);
      snprintf(s, sizeof(s), "  %s", girUz ? gir : "_");
      satirYaz(2, s);
      if (mesaj && millis() < mesajBitis) satirYaz(3, mesaj);
      else { mesaj = nullptr; satirYaz(3, "#=Tamam *=Sil/Geri"); }
      break;

    case B_SAAT:
      snprintf(s, sizeof(s), "Bolme %u  Alarm %u/%u", secBolme + 1, alarmIdx + 1, yeniAdet);
      satirYaz(0, s);
      satirYaz(1, "Saat gir (SSDD):");
      fmtSaat(f);
      satirYaz(2, f);
      if (mesaj && millis() < mesajBitis) satirYaz(3, mesaj);
      else { mesaj = nullptr; satirYaz(3, "#=Tamam *=Sil/Geri"); }
      break;

    case S_SAAT:
      satirYaz(0, "Saat ayari");
      satirYaz(1, "Saat gir (SSDD):");
      fmtSaat(f);
      satirYaz(2, f);
      if (mesaj && millis() < mesajBitis) satirYaz(3, mesaj);
      else { mesaj = nullptr; satirYaz(3, "#=Tamam *=Sil/Geri"); }
      break;

    case S_TARIH:
      satirYaz(0, "Tarih ayari");
      satirYaz(1, "Tarih (GGAAYYYY):");
      fmtTarih(f);
      satirYaz(2, f);
      if (mesaj && millis() < mesajBitis) satirYaz(3, mesaj);
      else { mesaj = nullptr; satirYaz(3, "#=Tamam *=Sil/Geri"); }
      break;
  }
}

// ============================================================
//  setup / loop
// ============================================================
void setup() {
  Serial.begin(115200);
  delay(500);

  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  Wire.begin();                       // LCD hatti
  Wire.setClock(100000);
  Wire1.begin(RTC_SDA, RTC_SCL);      // RTC + EEPROM hatti
  Wire1.setClock(100000);

  i2cTara(Wire,  "LCD hatti (Wire)");
  i2cTara(Wire1, "RTC hatti (Wire1)");

  uint8_t adres = lcdAdresiBul();
  if (adres) {
    Serial.print("LCD adresi: 0x");
    Serial.println(adres, HEX);
    lcd = new LiquidCrystal_I2C(adres, 20, 4);
    lcd->init();
    lcd->backlight();
    lcd->clear();
  } else {
    Serial.println("LCD bulunamadi, sadece Seri Monitor'e yazilacak.");
  }

  if (!rtc.begin(&Wire1)) {
    Serial.println("RTC (DS3231) bulunamadi! Wire1 hattinda 0x68 yok.");
    satirYaz(0, "RTC bulunamadi!");
    while (true) delay(1000);
  }
  if (rtc.lostPower()) {
    rtc.adjust(DateTime(F(__DATE__), F(__TIME__)));
    Serial.println("RTC saati derleme zamanina kuruldu. Menu 4 ile duzeltebilirsin.");
  }

  eeVar = cihazVar(Wire1, EE_ADRES);
  Serial.println(eeVar ? "EEPROM (AT24C32) bulundu." : "EEPROM bulunamadi, alarmlar kalici olmayacak!");
  alarmYukle();

  simdi = rtc.now();
  for (uint8_t c = 0; c < BOLME; c++) {
    Serial.printf("Bolme %u: %u alarm\n", c + 1, adet[c]);
  }

  // Wi-Fi ve web sunucusu
  satirYaz(0, "Wi-Fi baslatiliyor...");
  String ip = wifiBaslat();
  server.on("/", sayfaGonder);
  server.on("/durum", jsonGonder);
  server.begin();
  Serial.print(wifiAp ? "Kendi agi acildi: " AP_ADI "  Adres: http://" : "Wi-Fi baglandi. Adres: http://");
  Serial.println(ip);
  satirYaz(0, wifiAp ? "Ag: " AP_ADI : "Wi-Fi baglandi");
  satirYaz(1, "Web adresi:");
  satirYaz(2, ("http://" + ip).c_str());
  if (!wifiAp && MDNS.begin("ilackutusu")) {
    Serial.println("Ayrica: http://ilackutusu.local");
    satirYaz(3, "ilackutusu.local");
  } else {
    satirYaz(3, "");
  }
  telefonaBildir("Ilac kutusu", "Kutu internete baglandi, bildirimler calisiyor.");
  delay(3000);

  // Açılışta kısa bip
  digitalWrite(BUZZER_PIN, HIGH);
  delay(100);
  digitalWrite(BUZZER_PIN, LOW);
}

void loop() {
  server.handleClient();

  // Wi-Fi koparsa yeniden bağlanmayı dene (ev ağı modunda)
  if (!wifiAp && WiFi.status() != WL_CONNECTED && millis() - sonWifiDene > 15000) {
    sonWifiDene = millis();
    WiFi.reconnect();
  }

  char k = klavye.getKey();
  if (k) tusIsle(k);

  if (millis() - sonOku >= 200) {
    sonOku = millis();
    simdi = rtc.now();
    alarmKontrol();
    if (simdi.second() != sonSaniye) {
      sonSaniye = simdi.second();
      yenile = true;
    }
  }

  buzzerGuncelle();

  if (yenile) {
    yenile = false;
    ekranCiz();
  }
}

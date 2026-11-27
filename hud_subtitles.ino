/*
  HUD-субтитры: ESP32-C3 + OLED 128x64 (SSD1306, 7-pin SPI) + BLE
  Ядро: esp32 by Espressif 2.0.17
  Библиотека: U8g2 by olikraus (Library Manager) — нужна для кириллицы

  Протокол BLE: Nordic UART Service (NUS) — понимают
  "Serial Bluetooth Terminal" (Android), "Bluefruit Connect" / "nRF Connect" (iOS/Android).
  Каждая строка (до '\n' или паузы 150 мс) = новый субтитр.
  Команда "#clear" — очистить экран.
*/

#include <Arduino.h>
#include <U8g2lib.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>

// ---------- Пины дисплея (как в рабочем скетче) ----------
#define OLED_MOSI   6   // D1 (SDA)
#define OLED_CLK    4   // D0 (SCL)
#define OLED_DC     1   // DC
#define OLED_CS     7   // CS
#define OLED_RESET  0   // RES

// ---------- Зеркалирование для HUD (призма / зеркало) ----------
#define MIRROR_H  false   // true = отразить по горизонтали
#define MIRROR_V  false   // true = отразить по вертикали

// ---------- BLE ----------
#define DEVICE_NAME  "HUD-Subs"
#define SERVICE_UUID "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
#define RX_UUID      "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"  // телефон -> очки
#define TX_UUID      "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"  // очки -> телефон

// ---------- Текст ----------
#define FONT        u8g2_font_6x12_t_cyrillic   // ~21 символ в строке
static const int SCREEN_W  = 128;
static const int LINE_H    = 12;
static const int MAX_LINES = 5;                  // 5 * 12 = 60 px
static const int MAX_WRAP  = 40;
static const size_t RX_MAX = 512;
static const uint32_t COMMIT_IDLE_MS = 150;

U8G2_SSD1306_128X64_NONAME_F_4W_SW_SPI u8g2(U8G2_R0, OLED_CLK, OLED_MOSI, OLED_CS, OLED_DC, OLED_RESET);

BLEServer*         bleServer = nullptr;
BLECharacteristic* txChar    = nullptr;

// Буфер приёма (пишется из BLE-задачи, читается в loop)
portMUX_TYPE rxMux = portMUX_INITIALIZER_UNLOCKED;
char   rxBuf[RX_MAX + 1];
size_t rxLen = 0;
volatile uint32_t lastRxMs = 0;

volatile bool deviceConnected = false;
bool wasConnected = false;

String currentText = "";
bool needRedraw = true;

// ================= BLE callbacks =================
class ServerCB : public BLEServerCallbacks {
  void onConnect(BLEServer*) override    { deviceConnected = true; }
  void onDisconnect(BLEServer*) override { deviceConnected = false; }
};

class RxCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic* c) override {
    std::string v = c->getValue();
    portENTER_CRITICAL(&rxMux);
    size_t n = v.length();
    if (n > RX_MAX - rxLen) n = RX_MAX - rxLen;   // переполнение — лишнее отбрасываем
    memcpy(rxBuf + rxLen, v.data(), n);
    rxLen += n;
    lastRxMs = millis();
    portEXIT_CRITICAL(&rxMux);
  }
};

// ================= Перенос строк (UTF-8) =================
int wrapText(const String& text, String* out, int maxOut) {
  int count = 0;
  String line = "";
  int i = 0, len = text.length();

  while (i < len && count < maxOut) {
    while (i < len && text[i] == ' ') i++;
    if (i >= len) break;
    int j = i;
    while (j < len && text[j] != ' ') j++;
    String word = text.substring(i, j);
    i = j;

    String candidate = line.length() ? line + " " + word : word;
    if (u8g2.getUTF8Width(candidate.c_str()) <= SCREEN_W) {
      line = candidate;
      continue;
    }
    if (line.length()) {
      out[count++] = line;
      line = "";
      if (count >= maxOut) return count;
    }
    // Слово длиннее строки — режем по символам (не разрывая UTF-8)
    while (u8g2.getUTF8Width(word.c_str()) > SCREEN_W) {
      int cut = 0, k = 0, wl = word.length();
      while (k < wl) {
        int next = k + 1;
        while (next < wl && (word[next] & 0xC0) == 0x80) next++;
        if (u8g2.getUTF8Width(word.substring(0, next).c_str()) > SCREEN_W) break;
        cut = next;
        k = next;
      }
      if (cut == 0) cut = 1;
      out[count++] = word.substring(0, cut);
      word = word.substring(cut);
      if (count >= maxOut) return count;
    }
    line = word;
  }
  if (line.length() && count < maxOut) out[count++] = line;
  return count;
}

// ================= Отрисовка =================
void drawScreen() {
  u8g2.clearBuffer();
  u8g2.setFont(FONT);
  u8g2.setFontPosTop();

  if (currentText.length() == 0) {
    u8g2.drawUTF8(0, 0, DEVICE_NAME);
    u8g2.drawUTF8(0, LINE_H * 2, deviceConnected ? "Подключено" : "Ожидание BLE...");
  } else {
    static String lines[MAX_WRAP];
    int count = wrapText(currentText, lines, MAX_WRAP);
    int start = count > MAX_LINES ? count - MAX_LINES : 0;   // показываем последние строки
    for (int k = start; k < count; k++) {
      u8g2.drawUTF8(0, (k - start) * LINE_H, lines[k].c_str());
    }
  }
  u8g2.sendBuffer();
}

void handleMessage(String msg) {
  msg.replace("\r", "");
  msg.trim();
  if (msg.length() == 0) return;

  if (msg == "#clear") {
    currentText = "";
  } else {
    currentText = msg;
  }
  needRedraw = true;
  Serial.print("RX: ");
  Serial.println(msg);

  if (deviceConnected && txChar) {
    txChar->setValue("OK");
    txChar->notify();
  }
}

// ================= setup / loop =================
void setup() {
  Serial.begin(115200);

  u8g2.begin();
  // По умолчанию U8g2 шлёт A1/C8. A0/C0 — зеркальные варианты.
  if (MIRROR_H) u8g2.sendF("c", 0xA0);
  if (MIRROR_V) u8g2.sendF("c", 0xC0);
  u8g2.setFont(FONT);
  drawScreen();

  BLEDevice::init(DEVICE_NAME);
  BLEDevice::setMTU(185);   // длинные строки одним пакетом, если телефон согласится

  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(new ServerCB());

  BLEService* svc = bleServer->createService(SERVICE_UUID);

  txChar = svc->createCharacteristic(TX_UUID, BLECharacteristic::PROPERTY_NOTIFY);
  txChar->addDescriptor(new BLE2902());

  BLECharacteristic* rxChar = svc->createCharacteristic(
      RX_UUID, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  rxChar->setCallbacks(new RxCB());

  svc->start();

  BLEAdvertising* adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(SERVICE_UUID);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();

  Serial.println("BLE запущен: " DEVICE_NAME);
}

void loop() {
  // 1. Забираем готовую строку из буфера приёма
  char local[RX_MAX + 1];
  size_t n = 0;
  bool commit = false;

  portENTER_CRITICAL(&rxMux);
  if (rxLen > 0) {
    char* nl = (char*)memchr(rxBuf, '\n', rxLen);
    if (nl || (millis() - lastRxMs) > COMMIT_IDLE_MS || rxLen >= RX_MAX) {
      n = nl ? (size_t)(nl - rxBuf) : rxLen;
      memcpy(local, rxBuf, n);
      size_t consumed = nl ? n + 1 : n;
      memmove(rxBuf, rxBuf + consumed, rxLen - consumed);
      rxLen -= consumed;
      commit = true;
    }
  }
  portEXIT_CRITICAL(&rxMux);

  if (commit) {
    local[n] = '\0';
    handleMessage(String(local));
  }

  // 2. Подключение / отключение телефона
  if (deviceConnected != wasConnected) {
    wasConnected = deviceConnected;
    if (!deviceConnected) {
      delay(300);
      bleServer->startAdvertising();   // снова виден для телефона
      Serial.println("Телефон отключился, жду подключения");
    } else {
      Serial.println("Телефон подключён");
    }
    needRedraw = true;
  }

  // 3. Перерисовка только при изменениях
  if (needRedraw) {
    needRedraw = false;
    drawScreen();
  }

  delay(10);
}

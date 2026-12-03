// AiP1640 (TM1640互換) 8x16 LED Matrix デモ
// 注意: 基板の SDA/SCL 表記は I2C ではなく、TM1640 独自の2線式 (DIN/SCLK)。
//       Wire ライブラリは使わず、GPIO で直接叩く。
// BLE 版は extras/ble/ に退避してある
#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>

// ===== 配線 =====
static const int PIN_DIN  = D4; // モジュールの SDA (C3:GPIO6 / C6:GPIO22)
static const int PIN_SCLK = D5; // モジュールの SCL (C3:GPIO7 / C6:GPIO23)
// VCC -> 3.3V, GND -> GND

// AiP1640: GRID1..16 (16列) x SEG1..8 (8行)
// buf[x] の bit y が (x, y) のLED
static uint8_t buf[16];

// ---------- 低レベル通信 ----------
static inline void tick() { delayMicroseconds(2); }

static void tmStart() {
  digitalWrite(PIN_DIN, HIGH);
  digitalWrite(PIN_SCLK, HIGH); tick();
  digitalWrite(PIN_DIN, LOW);   tick();  // CLK=H の間に DIN H->L
  digitalWrite(PIN_SCLK, LOW);  tick();
}

static void tmStop() {
  digitalWrite(PIN_DIN, LOW);   tick();
  digitalWrite(PIN_SCLK, HIGH); tick();
  digitalWrite(PIN_DIN, HIGH);  tick();  // CLK=H の間に DIN L->H
}

static void tmWrite(uint8_t b) {  // LSB first, CLK立ち上がりでラッチ
  for (int i = 0; i < 8; i++) {
    digitalWrite(PIN_SCLK, LOW);
    digitalWrite(PIN_DIN, (b >> i) & 1); tick();
    digitalWrite(PIN_SCLK, HIGH);        tick();
  }
  digitalWrite(PIN_SCLK, LOW); tick();
}

static void tmCommand(uint8_t cmd) {
  tmStart(); tmWrite(cmd); tmStop();
}

// brightness: 0..7, on=false で消灯
static void setBrightness(uint8_t level, bool on = true) {
  tmCommand((on ? 0x88 : 0x80) | (level & 0x07));
}

static void show() {
  tmCommand(0x40);           // データ設定: アドレス自動インクリメント
  tmStart();
  tmWrite(0xC0);             // アドレス 0 から
  for (int i = 0; i < 16; i++) tmWrite(buf[i]);
  tmStop();
}

// ---------- 描画ヘルパ ----------
static void clear() { memset(buf, 0, sizeof(buf)); }
static void setPixel(int x, int y, bool on) {
  if (x < 0 || x >= 16 || y < 0 || y >= 8) return;
  if (on) buf[x] |= (1 << y); else buf[x] &= ~(1 << y);
}

// ハート (8x8, 各バイト=1列, bit0が上)
static const uint8_t HEART[8] = {
  0b00001100, 0b00011110, 0b00111110, 0b01111100,
  0b01111100, 0b00111110, 0b00011110, 0b00001100,
};

// ---------- BLE (超ミニマム: アドバタイズするだけ) ----------
class ServerCB : public BLEServerCallbacks {
  void onConnect(BLEServer *) override { Serial.println("BLE connected"); }
  void onDisconnect(BLEServer *s) override {
    Serial.println("BLE disconnected");
    s->getAdvertising()->start();  // 切断されたら再びアドバタイズ
  }
};

static void setupBLE() {
  BLEDevice::init("LED-Matrix");
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new ServerCB());
  BLEDevice::startAdvertising();
  Serial.println("BLE advertising as LED-Matrix");
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_DIN, OUTPUT);
  pinMode(PIN_SCLK, OUTPUT);
  digitalWrite(PIN_DIN, HIGH);
  digitalWrite(PIN_SCLK, HIGH);
  delay(50);

  setBrightness(3);
  Serial.println("AiP1640 8x16 demo start");
  setupBLE();
}

void loop() {
  // 1) 全点灯
  Serial.println("all on");
  memset(buf, 0xFF, sizeof(buf));
  show();
  delay(1000);

  // 2) 1ドットずつ走査 (向き・座標の確認用: x=0..15, y=0..7)
  Serial.println("pixel walk");
  for (int x = 0; x < 16; x++) {
    for (int y = 0; y < 8; y++) {
      clear(); setPixel(x, y, true); show();
      delay(30);
    }
  }

  // 3) 明るさ変化
  Serial.println("brightness");
  memset(buf, 0xFF, sizeof(buf));
  show();
  for (int b = 0; b < 8; b++) { setBrightness(b); delay(250); }
  setBrightness(3);

  // 4) ハートが横スクロール
  Serial.println("heart scroll");
  for (int off = -8; off <= 16; off++) {
    clear();
    for (int i = 0; i < 8; i++) {
      int x = off + i;
      if (x >= 0 && x < 16) buf[x] = HEART[i];
    }
    show();
    delay(80);
  }
}

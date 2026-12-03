// BLE だけの動作テスト (LEDマトリクス無し)
// - "LED-Matrix-Test" という名前でアドバタイズするだけ
// - 基板上のユーザーLEDがあれば (C6: GPIO15) 0.5秒ごとに点滅。C3 にはユーザーLEDが無いのでシリアルで確認
// - シリアルに 1秒ごとに稼働時間を出す
#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>

#ifdef LED_BUILTIN
static const int PIN_USER_LED = LED_BUILTIN;
#else
static const int PIN_USER_LED = -1;
#endif

class ServerCB : public BLEServerCallbacks {
  void onConnect(BLEServer *) override { Serial.println("BLE connected"); }
  void onDisconnect(BLEServer *s) override {
    Serial.println("BLE disconnected");
    s->getAdvertising()->start();
  }
};

void setup() {
  Serial.begin(115200);
  if (PIN_USER_LED >= 0) { pinMode(PIN_USER_LED, OUTPUT); digitalWrite(PIN_USER_LED, HIGH); }
  delay(1000);
  Serial.printf("boot (reset reason=%d)\n", (int)esp_reset_reason());

  Serial.println("ble init..."); Serial.flush();
  BLEDevice::init("LED-Matrix-Test");
  BLEServer *server = BLEDevice::createServer();
  server->setCallbacks(new ServerCB());
  BLEDevice::startAdvertising();
  Serial.printf("BLE advertising: LED-Matrix-Test  addr=%s\n",
                BLEDevice::getAddress().toString().c_str());
}

void loop() {
  static uint32_t last = 0;
  if (millis() - last >= 500) {
    last = millis();
    if (PIN_USER_LED >= 0) digitalWrite(PIN_USER_LED, !digitalRead(PIN_USER_LED));
    if ((last / 500) % 2 == 0) Serial.printf("alive %lus\n", last / 1000);
  }
}

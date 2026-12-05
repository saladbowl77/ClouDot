// ClouDot (クラウドット) — AiP1640 (TM1640互換) 8x16 LED Matrix + BLE 制御
// 注意: 基板の SDA/SCL 表記は I2C ではなく、TM1640 独自の2線式 (DIN/SCLK)。
//
// BLE: Nordic UART Service (NUS) 互換。デバイス名 "ClouDot"
//   テキスト (ASCII + ♥★♪☺→ などの記号, UTF-8) を書き込むと表示 (収まらなければスクロール)
//   コマンド:
//     /b 0-7      明るさ
//     /s ms       スクロール速度 (1ラインあたりのms, 10-1000)
//     /o h | v    向き: 横置き(16x8, 横書き) / 縦置き(8x16, 縦書き)
//     /f 0 | 1    天地反転 (180°回転)
//     /d l|u|r|d  文字の流れる向き: 左へ / 上へ / 右へ / 下へ
//                 (左右: 文字を横に並べて流す / 上下: 文字を縦に積んで流す)
//   ケースで上下が隠れるので、表示は物理的に上から数えた帯に収める:
//     文字 (高さ5段の3x5フォント)・ハート → 2〜6段目の5段
//     ドット絵 → 2〜7段目の6段 (Webページはこの帯の部分だけ描ける)
//   ドット絵は論理キャンバス全体を送るので、帯の外に描いても見えない
//     /heart /fill /clear
//     /state      現在の設定を返す
//     /help
//   バイナリ: 0x02 + 16バイト = 論理キャンバス (横:16x8 / 縦:8x16) を
//             行優先でビット詰め (i = y*W + x, byte[i>>3] の bit (i&7))
// 設定と最後に表示した内容 (テキスト/ドット絵/ハート等) は NVS に保存され、再起動後も残る
// USBシリアルからも同じテキストコマンドを送れる (改行区切り)
//
// ボタン (D1 - GND):
//   電源オフ中に長押し → 電源オン
//   電源オン中に短押し → BLE オン/オフ ("BT" → "ON"/"OFF" とパッと表示。
//                        オン中は文字の右上のドットが点滅、未接続のまま3分で自動オフ)
//   電源オン中に長押し → 電源オフ (表示を消して deep sleep。充電はオフのままでもOK)
//   ※ USB/電池をつないだ直後の起動 (コールドブート) は BLE オンで起動する
#include <Arduino.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <Preferences.h>
#include "esp_sleep.h"
#include "driver/gpio.h"
#include "font5x7.h"
#include "font3x5.h"

// ===== 配線 =====
static const int PIN_DIN  = D4; // モジュールの SDA (C3:GPIO6 / C6:GPIO22)
static const int PIN_SCLK = D5; // モジュールの SCL (C3:GPIO7 / C6:GPIO23)
static const int PIN_BTN  = D1; // ボタン (もう片方は GND)  (C3:GPIO3 / C6:GPIO1)

static const uint32_t LONG_PRESS_MS   = 1500;
static const uint32_t BLE_IDLE_OFF_MS = 3 * 60 * 1000;

// 物理バッファ: buf[x] の bit y が (x, y)  (x:0..15, y:0..7)
static uint8_t buf[16];

// ================= AiP1640 低レベル =================
static inline void tick() { delayMicroseconds(2); }

static void tmStart() {
  digitalWrite(PIN_DIN, HIGH);
  digitalWrite(PIN_SCLK, HIGH); tick();
  digitalWrite(PIN_DIN, LOW);   tick();
  digitalWrite(PIN_SCLK, LOW);  tick();
}
static void tmStop() {
  digitalWrite(PIN_DIN, LOW);   tick();
  digitalWrite(PIN_SCLK, HIGH); tick();
  digitalWrite(PIN_DIN, HIGH);  tick();
}
static void tmWrite(uint8_t b) {
  for (int i = 0; i < 8; i++) {
    digitalWrite(PIN_SCLK, LOW);
    digitalWrite(PIN_DIN, (b >> i) & 1); tick();
    digitalWrite(PIN_SCLK, HIGH);        tick();
  }
  digitalWrite(PIN_SCLK, LOW); tick();
}
static void tmCommand(uint8_t cmd) { tmStart(); tmWrite(cmd); tmStop(); }
// 表示の明るさ。show() のたびに「表示ON + 明るさ」を送り直す
// (起動直後など AiP1640 がコマンドを取りこぼしても、次の表示更新で必ず復帰するように)
static uint8_t displayLevel = 3;
static void setBrightness(uint8_t level) {
  displayLevel = level & 0x07;
  tmCommand(0x88 | displayLevel);
}
static void show() {
  tmCommand(0x40);                 // データ設定: アドレス自動インクリメント
  tmStart();
  tmWrite(0xC0);                   // アドレス 0 から
  for (int i = 0; i < 16; i++) tmWrite(buf[i]);
  tmStop();
  tmCommand(0x88 | displayLevel);  // 表示ON + 明るさ
}

// ================= 設定 =================
static bool portrait = false;  // true: 縦置き (論理 8x16)
static bool flipped  = false;  // 天地反転
static char dir      = 'l';    // 流れる向き: l/u/r/d
static uint8_t brightness = 3;
static uint16_t scrollMs = 60;
static const uint8_t fontH = 5;  // 文字の高さ: 5 (3x5フォント)。7 にすると 5x7 フォント
// 帯: 物理的な段 (横置き・天地反転なしで上から数えた py) ROW0 から ROWS 段
static const int VIS_ROW0 = 1, VIS_ROWS = 5;    // 文字・ハート
static const int DRAW_ROW0 = 1, DRAW_ROWS = 6;  // ドット絵
static Preferences prefs;

static int LW() { return portrait ? 8 : 16; }
static int LH() { return portrait ? 16 : 8; }

// ================= 論理キャンバス (128bit, 行優先) =================
static uint8_t canvas[16];
static void cClear() { memset(canvas, 0, sizeof(canvas)); }
static void cSet(int x, int y) {
  if (x < 0 || y < 0 || x >= LW() || y >= LH()) return;
  int i = y * LW() + x;
  canvas[i >> 3] |= 1 << (i & 7);
}
static bool cGet(int x, int y) {
  if (x < 0 || y < 0 || x >= LW() || y >= LH()) return false;
  int i = y * LW() + x;
  return (canvas[i >> 3] >> (i & 7)) & 1;
}
static void shiftCanvas(int dx, int dy) {
  uint8_t old[16];
  memcpy(old, canvas, sizeof(old));
  memset(canvas, 0, sizeof(canvas));
  for (int y = 0; y < LH(); y++)
    for (int x = 0; x < LW(); x++) {
      int sx = x - dx, sy = y - dy;
      if (sx < 0 || sy < 0 || sx >= LW() || sy >= LH()) continue;
      int i = sy * LW() + sx;
      if ((old[i >> 3] >> (i & 7)) & 1) cSet(x, y);
    }
}

static bool bleOn = false;

// 論理座標 → 物理座標 (向き・天地反転を反映)
static void mapXY(int x, int y, int &px, int &py) {
  if (!portrait) { px = x; py = y; }
  else           { px = y; py = 7 - x; }  // 90°回転
  if (flipped)   { px = 15 - px; py = 7 - py; }
}

// BLE オン中は右上 (文字の位置を指定していれば文字帯の右上) のドットを 0.5秒ごとに反転させて知らせる
static bool bleDotPhase() { return bleOn && (millis() / 500) % 2; }
static void dotXY(int &x, int &y);

// 論理キャンバス → 物理バッファ → 表示
static void present() {
  memset(buf, 0, sizeof(buf));
  int px, py;
  for (int y = 0; y < LH(); y++) {
    for (int x = 0; x < LW(); x++) {
      if (!cGet(x, y)) continue;
      mapXY(x, y, px, py);
      buf[px] |= 1 << py;
    }
  }
  if (bleDotPhase()) { int x, y; dotXY(x, y); mapXY(x, y, px, py); buf[px] ^= 1 << py; }
  show();
}

// ================= コンテンツ =================
enum Content : uint8_t { C_TEXT, C_HEART, C_FILL, C_CLEAR, C_FRAME };
static Content content = C_TEXT;
static String curText = "HELLO BLE!";

static const uint8_t HEART5[5] = {  // 5x5, 各バイト=1列, bit0が上
  0b00110, 0b01111, 0b11110, 0b01111, 0b00110,
};

// 流れる向きから決まる軸
static bool horiz() { return dir == 'l' || dir == 'r'; }   // 横に流れる?
static bool rev()   { return dir == 'r' || dir == 'd'; }   // 右/下へ?
static int  axisLen()  { return horiz() ? LW() : LH(); }   // スクロール軸の長さ
static int  crossLen() { return horiz() ? LH() : LW(); }   // 直交軸の長さ

// 見える帯の論理座標での開始位置。帯の向きは 横置き: y方向 / 縦置き: x方向
//   横置き: y = py (天地反転: 7-py)   縦置き: x = 7-py (天地反転: py)
static int bandStart(int row0 = VIS_ROW0, int rows = VIS_ROWS) {
  bool reversed = portrait != flipped;
  return reversed ? 8 - row0 - rows : row0;
}
static int drawBandStart() { return bandStart(DRAW_ROW0, DRAW_ROWS); }
static bool bandOnY() { return !portrait; }
// 直交方向に size ドットのものを置くときの開始位置 (帯と同じ向きなら帯の中、違えば中央)
static int crossOff(int size) {
  bool crossIsY = horiz();
  if (crossIsY == bandOnY()) return bandStart() + (VIS_ROWS - size) / 2;
  return (crossLen() - size) / 2;
}
// BLE 点滅ドット: 右端の、物理的に上から3段目 (DOT_ROW0 から 5段の帯の右上)
static const int DOT_ROW0 = 2;
static void dotXY(int &x, int &y) {
  int st = bandStart(DOT_ROW0, VIS_ROWS);
  if (bandOnY()) { x = LW() - 1; y = st; }
  else           { x = st + VIS_ROWS - 1; y = 0; }
}

// 1文字分の列データ (高さ fontH, bit0が上) を cols に入れて幅を返す
static int glyphCols(uint32_t cp, uint8_t cols[5]) {
  if (fontH == 5) {
    if (cp >= 0x20 && cp <= 0x7E) {
      const uint8_t *g = FONT3x5[cp - 0x20];
      memcpy(cols, g + 1, 5);
      return g[0];
    }
    const uint8_t *g = glyphFor(cp);
    if (!g) { const uint8_t *q = FONT3x5['?' - 0x20]; memcpy(cols, q + 1, 5); return q[0]; }
    // 記号は 5x7 から一番多くのドットが残る 5段を切り出す
    int best = 0, bestCnt = -1;
    for (int sh = 0; sh <= 2; sh++) {
      int cnt = 0;
      for (int k = 0; k < 5; k++) cnt += __builtin_popcount((g[k] >> sh) & 0x1F);
      if (cnt > bestCnt) { bestCnt = cnt; best = sh; }
    }
    for (int k = 0; k < 5; k++) cols[k] = (g[k] >> best) & 0x1F;
    return 5;
  }
  const uint8_t *g = glyphFor(cp);
  if (!g) g = FONT5x7['?' - 0x20];  // 未対応の文字 (日本語など) は '?'
  memcpy(cols, g, 5);
  return 5;
}

// テキストを「ライン」の列に展開する。
// ライン = スクロール軸に直交する1列(左右に流す時) or 1行(上下に流す時)
static uint16_t strip[1536];
static int stripLen = 0;

static void buildStrip(const String &s) {
  stripLen = 0;
  const int maxLen = sizeof(strip) / sizeof(strip[0]);
  for (size_t i = 0; i < s.length() && stripLen + 9 < maxLen; i++) {
    // UTF-8 デコード
    uint8_t c = (uint8_t)s[i];
    uint32_t cp = c;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
    if (extra) cp = c & (0x3F >> extra);
    for (int e = 0; e < extra && i + 1 < s.length(); e++) cp = (cp << 6) | ((uint8_t)s[++i] & 0x3F);
    if (cp < 0x20 || cp == 0xFE0F || cp == 0xFE0E || cp == 0x200D) continue;  // 制御文字・絵文字の異体字セレクタ等は無視
    uint8_t g[5];
    int w = glyphCols(cp, g);
    if (horiz()) {  // 文字を横に並べる: 1列ずつ、文字の帯に置く
      int off = crossOff(fontH);
      for (int k = 0; k < w; k++) strip[stripLen++] = (uint16_t)g[k] << off;
    } else {        // 文字を縦に積む: 1行ずつ、横方向は中央寄せ
      int off = crossOff(w);
      for (int r = 0; r < fontH; r++) {
        uint16_t line = 0;
        for (int k = 0; k < w; k++) if ((g[k] >> r) & 1) line |= 1 << (k + off);
        strip[stripLen++] = line;
      }
    }
    strip[stripLen++] = 0;  // 文字間
  }
  if (stripLen > 0) stripLen--;
}

static void drawLine(int s, uint16_t line) {
  for (int b = 0; b < crossLen(); b++) {
    if (!((line >> b) & 1)) continue;
    if (horiz()) cSet(s, b); else cSet(b, s);
  }
}

static bool scrolling = false;
static int scrollPos = 0;
static uint32_t lastStep = 0;

// strip を表示する。収まるなら中央に静止表示、収まらなければスクロール開始
static void showStrip() {
  if (stripLen <= axisLen()) {
    scrolling = false;
    cClear();
    int off = (axisLen() - stripLen) / 2;
    for (int i = 0; i < stripLen; i++) drawLine(off + i, strip[i]);
    present();
  } else {
    scrolling = true;
    scrollPos = 0;
    lastStep = 0;
  }
}

// ===== お知らせ表示 ("BT" → "ON") =====
// ページを順にパッと切り替えて表示し、終わったら元のコンテンツに戻る。
// 収まらないページは1回スクロール
static const uint32_t NOTICE_HOLD_MS[2] = {800, 1500};
static bool noticeOn = false;
static const char *noticePages[2];
static int noticePage = 0;
static uint32_t noticeUntil = 0;  // 静止ページの終了時刻 (スクロール中は 0)

static void noticeShowPage() {
  buildStrip(noticePages[noticePage]);
  showStrip();
  noticeUntil = scrolling ? 0 : millis() + NOTICE_HOLD_MS[noticePage];
}

static void renderContent();
static void noticeNext() {
  if (++noticePage < 2) noticeShowPage();
  else renderContent();  // noticeOn も解除される
}

static void showNotice(const char *line1, const char *line2) {
  noticePages[0] = line1;
  noticePages[1] = line2;
  noticePage = 0;
  noticeOn = true;
  noticeShowPage();
}

// コンテンツ or 向きが変わったら呼ぶ (お知らせ表示中なら打ち切る)
static void renderContent() {
  noticeOn = false;
  scrolling = false;
  switch (content) {
    case C_TEXT:
      buildStrip(curText);
      showStrip();
      break;
    case C_HEART: {
      cClear();
      int ox = bandOnY() ? (LW() - 5) / 2 : bandStart();
      int oy = bandOnY() ? bandStart() : (LH() - 5) / 2;
      for (int k = 0; k < 5; k++)
        for (int r = 0; r < 5; r++)
          if ((HEART5[k] >> r) & 1) cSet(ox + k, oy + r);
      present();
      break;
    }
    case C_FILL:  memset(canvas, 0xFF, sizeof(canvas)); present(); break;
    case C_CLEAR: cClear(); present(); break;
    case C_FRAME: present(); break;
  }
}

static void updateNotice() {
  if (noticeOn && !scrolling && (int32_t)(millis() - noticeUntil) >= 0) noticeNext();
}

static void updateScroll() {
  if (!scrolling) return;
  uint32_t now = millis();
  if (now - lastStep < scrollMs) return;
  lastStep = now;
  int A = axisLen();
  int total = stripLen + A;
  cClear();
  for (int s = 0; s < A; s++) {
    // 左/上へ: 末端側から入って s=0 側へ抜ける / 右/下へ: その逆
    int idx = rev() ? s - (scrollPos - stripLen) : s + scrollPos - A;
    if (idx >= 0 && idx < stripLen) drawLine(s, strip[idx]);
  }
  present();
  scrollPos = (scrollPos + 1) % total;
  if (noticeOn && scrollPos == 0) noticeNext();  // お知らせは1回流したら次へ
}

// 表示内容の保存 (リアルタイム描画でフラッシュを酷使しないよう、変更から2秒後にまとめて書く)
static bool contentDirty = false;
static uint32_t contentChangedAt = 0;
static void markContentDirty() { contentDirty = true; contentChangedAt = millis(); }
static void saveContent() {
  contentDirty = false;
  prefs.putUChar("content", content);
  prefs.putString("text", curText);
  if (content == C_FRAME) prefs.putBytes("canvas", canvas, sizeof(canvas));
  Serial.println("saved");
}
static void saveContentIfIdle() {
  if (contentDirty && millis() - contentChangedAt >= 2000) saveContent();
}

static void saveSettings() {
  prefs.putBool("portrait", portrait);
  prefs.putBool("flipped", flipped);
  prefs.putChar("dir", dir);
  prefs.putUChar("bright", brightness);
  prefs.putUShort("speed", scrollMs);
}

// ================= BLE =================
#define NUS_SERVICE "6E400001-B5A3-F393-E0A9-E50E24DCCA9E"
#define NUS_RX      "6E400002-B5A3-F393-E0A9-E50E24DCCA9E"  // 書き込み
#define NUS_TX      "6E400003-B5A3-F393-E0A9-E50E24DCCA9E"  // 通知

static BLEServer *bleServer = nullptr;
static BLECharacteristic *txChar = nullptr;
static volatile bool bleConnected = false;
static volatile uint32_t bleIdleSince = 0;  // 未接続になった時刻 (自動オフ用)

// BLEコールバックは別タスクなので、受信データはキュー経由で loop() に渡す
static QueueHandle_t rxQueue;
struct RxMsg { uint16_t len; uint8_t data[256]; };

static void reply(const String &s) {
  Serial.println(s);
  if (bleConnected && txChar) {
    txChar->setValue((uint8_t *)s.c_str(), s.length());
    txChar->notify();
  }
}

static void replyState() {
  reply(String("state o=") + (portrait ? "v" : "h") + " f=" + (flipped ? "1" : "0") +
        " d=" + dir + " b=" + brightness + " s=" + scrollMs + " v=" + drawBandStart() + " n=" + DRAW_ROWS);
}

class ServerCB : public BLEServerCallbacks {
  void onConnect(BLEServer *) override { bleConnected = true; Serial.println("BLE connected"); }
  void onDisconnect(BLEServer *s) override {
    bleConnected = false;
    bleIdleSince = millis();
    Serial.println("BLE disconnected");
    if (bleOn) s->getAdvertising()->start();
  }
};

class RxCB : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    RxMsg m;
    m.len = min((size_t)c->getLength(), sizeof(m.data));
    memcpy(m.data, c->getData(), m.len);
    xQueueSend(rxQueue, &m, 0);
  }
};

static ServerCB serverCB;
static RxCB rxCB;

static void setupBLE() {
  BLEDevice::init("ClouDot");
  BLEDevice::setMTU(247);
  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(&serverCB);
  BLEService *svc = bleServer->createService(NUS_SERVICE);
  txChar = svc->createCharacteristic(NUS_TX, BLECharacteristic::PROPERTY_NOTIFY);
  BLECharacteristic *rx = svc->createCharacteristic(
      NUS_RX, BLECharacteristic::PROPERTY_WRITE | BLECharacteristic::PROPERTY_WRITE_NR);
  rx->setCallbacks(&rxCB);
  svc->start();
  BLEAdvertising *adv = BLEDevice::getAdvertising();
  adv->addServiceUUID(NUS_SERVICE);
  adv->setScanResponse(true);
  BLEDevice::startAdvertising();
}

static void bleStart() {
  if (bleOn) return;
  setupBLE();
  bleOn = true;
  bleIdleSince = millis();
  Serial.println("BLE on");
  showNotice("BT", "ON");
}

static void bleStop(bool notice = true) {
  if (!bleOn) return;
  bleOn = false;
  txChar = nullptr;
  // 接続が残ったまま deinit すると、後から来る切断イベントが解放済みのサーバーを触って
  // ヒープが壊れ再起動する (コールドブート扱いで BLE オンに戻ってしまう)。先に切断を済ませる
  if (bleConnected) {
    for (auto &p : bleServer->getPeerDevices(false)) bleServer->disconnect(p.first);
    uint32_t t0 = millis();
    while (bleConnected && millis() - t0 < 1000) delay(10);
    delay(50);
  }
  bleConnected = false;
  bleServer = nullptr;
  BLEDevice::deinit(false);
  Serial.println("BLE off");
  if (notice) showNotice("BT", "OFF"); else present();
}

// ================= 電源 =================
// deep sleep に入る。ボタン(LOW)で起床 → setup() からやり直し
static void enterDeepSleep() {
  // AiP1640 の信号線を HIGH (アイドル) のまま保持して、スリープ中に誤データが入らないように
  gpio_hold_en((gpio_num_t)PIN_DIN);
  gpio_hold_en((gpio_num_t)PIN_SCLK);
#if SOC_GPIO_SUPPORT_HOLD_IO_IN_DSLP && !SOC_GPIO_SUPPORT_HOLD_SINGLE_IO_IN_DSLP
  gpio_deep_sleep_hold_en();
#endif
  gpio_pullup_en((gpio_num_t)PIN_BTN);
  gpio_pulldown_dis((gpio_num_t)PIN_BTN);
#if SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
  esp_deep_sleep_enable_gpio_wakeup(1ULL << PIN_BTN, ESP_GPIO_WAKEUP_GPIO_LOW);
#else
  esp_sleep_enable_ext1_wakeup_io(1ULL << PIN_BTN, ESP_EXT1_WAKEUP_ANY_LOW);
#endif
  Serial.println("deep sleep"); Serial.flush();
  esp_deep_sleep_start();
}

static void powerOff() {
  Serial.println("power off");
  if (contentDirty) saveContent();
  noticeOn = false;
  bleStop(false);
  while (digitalRead(PIN_BTN) == LOW) delay(10);  // 離すまで待つ (押したままだと即起床するので)
  delay(50);
  // AiP1640 はコマンドを取りこぼすことがあるので、表示データを全部 0 にしてから
  // 表示OFF を何度か送る (OFF を取りこぼしても真っ暗になるように)
  memset(buf, 0, sizeof(buf));
  for (int i = 0; i < 3; i++) {
    show();
    tmCommand(0x80);  // 表示OFF
    delay(2);
  }
  enterDeepSleep();
}

// ================= コマンド処理 =================
static void setContent(Content c) { content = c; renderContent(); markContentDirty(); }

static void handleText(String s) {
  s.trim();
  if (s.length() == 0) return;
  if (!s.startsWith("/")) {
    curText = s;
    setContent(C_TEXT);
    reply("ok text");
    return;
  }

  int sp = s.indexOf(' ');
  String cmd = sp < 0 ? s : s.substring(0, sp);
  String arg = sp < 0 ? "" : s.substring(sp + 1);
  arg.trim();

  if (cmd == "/b") {
    brightness = constrain(arg.toInt(), 0, 7);
    setBrightness(brightness);
    saveSettings(); replyState();
  } else if (cmd == "/s") {
    scrollMs = constrain(arg.toInt(), 10, 1000);
    saveSettings(); replyState();
  } else if (cmd == "/o") {
    bool p = (arg == "v");
    if (p != portrait) {
      portrait = p;
      if (content == C_FRAME) { cClear(); markContentDirty(); }  // 縦横でキャンバス形状が変わるので描画は破棄
      renderContent();
    }
    saveSettings(); replyState();
  } else if (cmd == "/f") {
    int oldBand = drawBandStart();
    flipped = arg.length() ? (arg == "1") : !flipped;
    if (content == C_FRAME && drawBandStart() != oldBand) {  // ドット絵が見える帯からずれないように平行移動
      int d = drawBandStart() - oldBand;
      shiftCanvas(bandOnY() ? 0 : d, bandOnY() ? d : 0);
      markContentDirty();
    }
    renderContent();
    saveSettings(); replyState();
  } else if (cmd == "/d") {
    if (arg == "l" || arg == "u" || arg == "r" || arg == "d") dir = arg[0];
    renderContent();
    saveSettings(); replyState();
  } else if (cmd == "/dump") {  // デバッグ: 物理バッファを表示
    String o = "buf";
    for (int i = 0; i < 16; i++) { o += ' '; o += String(buf[i], HEX); }
    o += bleOn ? " ble=1" : " ble=0";
    o += scrolling ? " scroll=1" : " scroll=0";
    o += " content=" + String((int)content);
    reply(o);
  } else if (cmd == "/state") {
    replyState();
  } else if (cmd == "/heart") {
    setContent(C_HEART); reply("ok heart");
  } else if (cmd == "/fill") {
    setContent(C_FILL); reply("ok fill");
  } else if (cmd == "/clear") {
    setContent(C_CLEAR); reply("ok clear");
  } else if (cmd == "/ble") {
    if (arg == "0") bleStop(); else bleStart();
  } else if (cmd == "/off") {
    reply("ok off");
    delay(100);  // 返信を送り切る
    powerOff();
  } else if (cmd == "/help") {
    reply("text | /b 0-7 | /s ms | /o h|v | /f 0|1 | /d l|u|r|d | /heart | /fill | /clear | /state | /ble 0|1 | /off");
  } else {
    reply("unknown: " + cmd);
  }
}

static void handleRx(const uint8_t *d, size_t len) {
  if (len == 17 && d[0] == 0x02) {  // ドット絵フレーム (論理キャンバス)
    memcpy(canvas, d + 1, 16);
    setContent(C_FRAME);
    reply("ok frame");
    return;
  }
  handleText(String((const char *)d, len));
}

// ================= ボタン =================
static bool btnIgnoreUntilRelease = false;  // 電源オン時の長押しをそのまま拾わないように

static void handleButton() {
  static bool prev = false, longFired = false;
  static uint32_t downAt = 0;
  bool pressed = digitalRead(PIN_BTN) == LOW;
  uint32_t now = millis();
  if (btnIgnoreUntilRelease) {
    if (!pressed) btnIgnoreUntilRelease = false;
    prev = pressed;
    return;
  }
  if (pressed && !prev) { downAt = now; longFired = false; }
  if (pressed && !longFired && now - downAt >= LONG_PRESS_MS) { longFired = true; powerOff(); }
  if (!pressed && prev && !longFired && now - downAt >= 30) {  // 30ms未満はチャタリングとして無視
    if (bleOn) bleStop(); else bleStart();
  }
  prev = pressed;
}

// ================= 省電力 =================
// BLE オフ & USB 非接続のときは、次のスクロールまで (静止表示ならボタンが押されるまで) light sleep。
// AiP1640 は MCU が寝ていても表示を保持するので、表示は消えない。
static void idleSleep() {
  bool usb = (bool)Serial;  // USB ホストにつながっている間は寝ない (シリアル/書き込みが切れるので)
  if (bleOn || usb || contentDirty || noticeOn || digitalRead(PIN_BTN) == LOW) { delay(1); return; }
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  if (scrolling) {
    int32_t remain = (int32_t)scrollMs - (int32_t)(millis() - lastStep);
    if (remain <= 2) return;
    esp_sleep_enable_timer_wakeup((uint64_t)remain * 1000);
  }
  gpio_wakeup_enable((gpio_num_t)PIN_BTN, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_light_sleep_start();
}

void setup() {
  setCpuFrequencyMhz(80);
  Serial.begin(115200);
  // USB はつながっているがシリアルを誰も読んでいないと、送信バッファが詰まって println が
  // 1回あたり最大2秒ブロックし、BLE で書き込むたびに表示が固まる。詰まったら待たずに捨てる
  Serial.setTxTimeoutMs(0);
  pinMode(PIN_BTN, INPUT_PULLUP);
  gpio_hold_dis((gpio_num_t)PIN_DIN);
  gpio_hold_dis((gpio_num_t)PIN_SCLK);
  pinMode(PIN_DIN, OUTPUT);
  pinMode(PIN_SCLK, OUTPUT);
  digitalWrite(PIN_DIN, HIGH);
  digitalWrite(PIN_SCLK, HIGH);

  esp_sleep_wakeup_cause_t wake = esp_sleep_get_wakeup_cause();
  bool fromSleep = (wake == ESP_SLEEP_WAKEUP_GPIO || wake == ESP_SLEEP_WAKEUP_EXT1);
  if (fromSleep) {
    // 電源オン判定: LONG_PRESS_MS 押し続けたらオン、途中で離したらまた寝る
    uint32_t t0 = millis();
    while (digitalRead(PIN_BTN) == LOW && millis() - t0 < LONG_PRESS_MS) delay(10);
    if (millis() - t0 < LONG_PRESS_MS) enterDeepSleep();
    btnIgnoreUntilRelease = true;
  }
  delay(200);  // 電源投入直後の AiP1640 の立ち上がり待ち

  prefs.begin("ledmatrix", false);
  portrait   = prefs.getBool("portrait", false);
  flipped    = prefs.getBool("flipped", false);
  dir        = prefs.getChar("dir", 'l');
  if (!strchr("lurd", dir)) dir = 'l';
  brightness = prefs.getUChar("bright", 3);
  scrollMs   = prefs.getUShort("speed", 60);
  curText    = prefs.getString("text", "HELLO OMMF 2026♥");
  content    = (Content)prefs.getUChar("content", C_TEXT);
  if (content > C_FRAME) content = C_TEXT;
  if (content == C_FRAME && prefs.getBytes("canvas", canvas, sizeof(canvas)) != sizeof(canvas)) content = C_CLEAR;
  setBrightness(brightness);

  rxQueue = xQueueCreate(8, sizeof(RxMsg));
  renderContent();
  Serial.println(fromSleep ? "power on (button)" : "power on (cold boot)");
  if (!fromSleep) bleStart();  // USB/電池をつないだ直後は BLE オンで起動
  replyState();
}

void loop() {
  RxMsg m;
  while (xQueueReceive(rxQueue, &m, 0) == pdTRUE) handleRx(m.data, m.len);

  static String line;
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') { if (line.length()) handleText(line); line = ""; }
    else line += c;
  }

  handleButton();

  if (bleOn && !bleConnected && millis() - bleIdleSince > BLE_IDLE_OFF_MS) {
    Serial.println("BLE idle timeout");
    bleStop();
  }

  // 静止表示中の BLE ドット点滅
  static bool lastPhase = false;
  if (!scrolling && bleDotPhase() != lastPhase) present();
  lastPhase = bleDotPhase();

  updateScroll();
  updateNotice();
  saveContentIfIdle();
  idleSleep();
}

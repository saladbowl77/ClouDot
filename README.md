# LED Matrix BLE

XIAO ESP32-C3 / C6 と AiP1640 (TM1640 互換) 8x16 LED マトリクスで作る、BLE で操作できる小さな LED 表示器です。
ファームウェア (PlatformIO / Arduino) と、ブラウザから操作する Web Bluetooth コントローラ (`web/`) で構成されています。

## 構成

```
src/            ファームウェア本体 (BLE 制御・表示・ボタン・電源管理)
web/index.html  Web Bluetooth コントローラ (単一 HTML)
ble_only/       LED なしで BLE だけを確認するテスト用ファームウェア
extras/         初期の LED デモ (参考用)
wrangler.jsonc  web/ を Cloudflare Workers に静的デプロイする設定
```

## ハードウェア

| モジュール | XIAO | C3 | C6 |
| --- | --- | --- | --- |
| SDA (= DIN) | D4 | GPIO6 | GPIO22 |
| SCL (= SCLK) | D5 | GPIO7 | GPIO23 |
| VCC | 3.3V | | |
| GND | GND | | |
| ボタン | D1 – GND | GPIO3 | GPIO1 |

基板の SDA/SCL 表記は I2C ではなく TM1640 独自の 2 線式です。`Wire` は使わず GPIO を直接叩いています。

## ビルドと書き込み

[PlatformIO](https://platformio.org/) が必要です。

```sh
pio run -t upload                  # XIAO ESP32-C3 (デフォルト)
pio run -e xiao_c6 -t upload       # XIAO ESP32-C6
pio run -e ble_only_c3 -t upload   # BLE だけのテスト (C3)
pio run -e ble_only_c6 -t upload   # BLE だけのテスト (C6)
pio device monitor                 # シリアルモニタ (115200)
```

C6 は公式 espressif32 プラットフォームの Arduino が未対応のため、pioarduino 版を使っています。

## 使い方

### Web コントローラ

`web/index.html` を Chrome / Edge など Web Bluetooth 対応ブラウザで開き、`LED-Matrix` に接続します。
テキスト送信、ドット絵の描画、明るさ・向き・スクロールなどの設定ができます。
Web Bluetooth は HTTPS (または localhost) でしか動かないので、公開する場合は HTTPS で配信してください。

Cloudflare Workers へのデプロイ:

```sh
npx wrangler deploy
```

### BLE プロトコル

Nordic UART Service (NUS) 互換、デバイス名は `LED-Matrix` です。
USB シリアルからも同じテキストコマンドを改行区切りで送れます。

テキスト (ASCII と ♥★♪☺→ などの記号、UTF-8) を書き込むとそのまま表示し、収まらない場合はスクロールします。

| コマンド | 内容 |
| --- | --- |
| `/b 0-7` | 明るさ |
| `/s ms` | スクロール速度 (1 ラインあたりの ms、10–1000) |
| `/o h` \| `/o v` | 向き: 横置き (16x8) / 縦置き (8x16) |
| `/f 0` \| `/f 1` | 天地反転 (180° 回転) |
| `/d l\|u\|r\|d` | 文字の流れる向き (左 / 上 / 右 / 下) |
| `/heart` `/fill` `/clear` | ハート / 全点灯 / 消灯 |
| `/state` | 現在の設定を返す |
| `/help` | ヘルプ |

**ドット絵 (バイナリ):** `0x02` + 16 バイト。論理キャンバス (横: 16x8 / 縦: 8x16) を行優先でビット詰めします
(`i = y*W + x` → `byte[i >> 3]` の bit `i & 7`)。

ケースで上下が隠れるため、文字とハートは物理的に上から 2〜6 段目、ドット絵は 2〜7 段目の帯に収めて表示します。

設定と最後に表示した内容は NVS に保存され、再起動後も残ります。

### ボタン (D1)

| 状態 | 操作 | 動作 |
| --- | --- | --- |
| 電源オフ | 長押し | 電源オン |
| 電源オン | 短押し | BLE オン/オフ (未接続のまま 3 分で自動オフ。オン中は右上のドットが点滅) |
| 電源オン | 長押し | 電源オフ (表示を消して deep sleep) |

USB や電池をつないだ直後のコールドブートでは、BLE オンの状態で起動します。

## ライセンス

[MIT License](LICENSE)

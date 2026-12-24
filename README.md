# Sony DSC-QX10 Controller

Sony DSC-QX10 をスマートフォン以外の機器から操作するための、非公式コントローラ集です。
Raspberry Pi / M5Stack Basic / M5Stack Core2 / M5Dial の4種類に対応し、実機でライブビュー・ズーム・シャッターを確認しています。

## 大事な前提

- QX10 の Wi-Fi はアドホックではなく、通常の WPA2 アクセスポイント（Wi-Fi Direct 親機）として振る舞います。通常の子機接続＋DHCP でつながります。
- SSID は `DIRECT-XXXX:DSC-QX10` の形式です。末尾は `QX10` ではなく `DSC-QX10` です。
- SSID とパスワードは、QX10 のバッテリーカバーの内側に印刷されています。
- カメラ側 API は `http://10.0.0.1:10000/sony/camera`（Sony Camera Remote API）です。
- 接続前に QX10 の電源を入れてください。シリアルモニタは 115200 bps です。

> 公開用コードでは SSID とパスワードをプレースホルダに置き換えています。自分のカメラの値を書き込んだファイルを、そのまま公開リポジトリへ push しないでください。

## 構成

| フォルダ | 対象 | 内容 |
| --- | --- | --- |
| `raspberry-pi/` | Raspberry Pi 4 | Web コントローラと接続スクリプト |
| `m5stack-basic/qx10_m5stack_basic/` | M5Stack Basic | ライブビュー、ズーム、シャッター |
| `m5stack-core2/qx10_m5stack_core2/` | M5Stack Core2 | タッチ AF、静止画・動画切り替え、画面サイズ切り替え（Core2.1.2） |
| `m5dial/qx10_m5dial/` | M5Dial | 円形 LCD 表示、ダイヤルズーム、焦点距離表示（Dial1.0） |

## Raspberry Pi

```sh
QX_SSID='DIRECT-XXXX:DSC-QX10' QX_PASS='パスワード' sudo -E sh qx10_pi_run.sh
```

実行後、Pi のブラウザで `http://localhost:8765` を開きます。Ctrl+C で終了し、自宅 Wi-Fi 管理に戻ります。
接続だけ確認したいときは `qx10_connect_test.sh` を使います。

## M5Stack Basic

- ライブラリ: M5Unified
- ボード: M5Stack Basic
- スケッチ内の `QX_SSID` と `QX_PASSWORD` を自分のカメラの値に書き換えて書き込みます。
- A: ズームアウト（長押し）／ B: シャッター ／ C: ズームイン（長押し）

## M5Stack Core2（Core2.1.2）

- ライブラリ: M5Unified
- ボード: M5Stack Core2
- シャッターは画面タッチのみです。静止画はタップでタッチ AF＋撮影、動画はタップで AF＋録画開始、再タップで停止します。
- 画面下の A（MENU）を押すたびに、B/C の割り当てが「ズームアウト／ズームイン」「静止画・動画切り替え／画面サイズ切り替え」「POWER OFF／Change SSID」で切り替わります。POWER OFF は Core2 の電源 OFF、Change SSID は再起動してスマホ設定モードで立ち上がります。
- 上部ステータスバー中央に焦点距離（25〜250mm 換算・近似）を表示します。
- SSID／パスワードは本体に保存されます。起動して接続が始まる間にボタン C を押しているとスマホ設定モード（AP `QX10-Setup`、ブラウザで `http://192.168.4.1`）に入ります。A ボタンで中止・再起動します。

## M5Dial（Dial1.0）

- ライブラリ: M5Unified＋M5Dial
- ボード: M5Dial
- 円形 LCD いっぱいにライブビューを表示します（中央正方形クロップ）。
- センターボタン短押し: シャッター（動画時は録画開始／停止）。長押し 0.8 秒: 静止画・動画切り替え。
- ダイヤル右回転: ズームイン、左回転: ズームアウト。1 クリックごとに一定量ステップします。
- 画面下部に焦点距離（25〜250mm 換算・近似）、Still/Movie、バージョンを表示します。
- SSID／パスワードは本体に保存されます。起動時にセンターボタンを押しているとスマホ設定モードに入ります。

## 注意

- 本プロジェクトは Sony の公式製品・公式サポートではありません。
- 焦点距離表示はズーム位置からの換算による近似です。
- Chromebook 単体での再確認は未実施です。SSID が正しければ通常の子機としてつながり、`raspberry-pi/qx10_controller.py` がそのまま使える見込みです。

## ライセンス

MIT License（[LICENSE](LICENSE) を参照）

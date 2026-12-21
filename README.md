# StereoEventRecorder (M2_Research)

2台の Raspberry Pi 5 + Prophesee GenX320 イベントカメラ（Sync ピン間を同軸ケーブルで接続）を用いた、**インタラクティブ連続撮影対応のステレオイベントレコーダー**です。

親ラズパイ（Master）側で `Enter` / `/` / `q` キーを操作するだけで、Master・Slave 両カメラのハードウェア同期撮影、起動時1回の独立ホットピクセルマスク適用、クラスローテーション連番管理、および EVT3 24bit タイムスタンプ境界（約 16.777 秒）対策を一貫して行います。

---

## システム構成

- **子ラズパイ（Slave）**: `--slave` モードで TCP 待ち受け・GenX320 Slave 同期・自身の `config/hot_pixels_slave.json` 適用・ローカルへの `.raw` 保存を担当
- **親ラズパイ（Master）**: `--master --slave-host <子PiのIP>` で起動し、以下の順で自動制御します:
  1. Slave へ TCP 接続し `HELLO`
  2. **Slave → Master の順にストリーム開始**（ハードウェア同期確立を確認）
  3. 起動時に1回だけ両側でウォームアップ（デフォルト 5 秒）後、各カメラ独立に V4L2 ホットピクセルマスクを適用
  4. 待機ループに入り、`Enter` ごとに共通ハードウェア時刻 `[t_start, t_end]` で 2.5 秒撮影
  5. 撮影ごとに Master 側にペア情報（`.sync.json`）を保存
  6. `q + Enter` / `Ctrl+C` で両側のホットピクセルマスクを解除して安全に終了

---

## 1. ビルド

両方のラズパイでビルドします（Metavision SDK / HAL と V4L2 環境が必要です）。

```bash
cd build
./build.sh
```

ユニットテストを実行する場合:

```bash
cd build
ctest --output-on-failure
```

---

## 2. ホットピクセルキャリブレーション（各カメラ独立）

各ラズパイでカメラを遮光した状態でキャリブレーションを実行します。

**親ラズパイ（Master）:**
```bash
./scripts/calibrate_hot_pixels.sh -r master
# -> config/hot_pixels_master.json が生成されます
```

**子ラズパイ（Slave）:**
```bash
./scripts/calibrate_hot_pixels.sh -r slave
# -> config/hot_pixels_slave.json が生成されます
```

> **補足**: `hot_pixels_master.json` / `hot_pixels_slave.json` が存在しない場合、または `--no-mask` を指定した場合は、そのカメラのみホットピクセルマスク無しで撮影を続行します。

---

## 3. ステレオ撮影の実行

Wi-Fi（または有線 LAN）で 2 台のラズパイが TCP ポート（デフォルト `5000`）で通信できる状態にしておきます。

### Step A: 子ラズパイ（Slave）を先に起動

```bash
./build/stereo_event_recorder --slave -d ./recordings_slave
```

### Step B: 親ラズパイ（Master）を起動

```bash
./build/stereo_event_recorder --master --slave-host <子PiのIPアドレス> -d ./recordings_master
```

主なオプション:
- `-t, --time <sec>`: 1試行の撮影時間（デフォルト `2.5`）
- `-c, --config <path>`: クラス設定 JSON（デフォルト `config/recording_config.json`）
- `--port <port>`: TCP 制御ポート（デフォルト `5000`）
- `--warmup <sec>`: 起動時のホットピクセルマスク適用前ウォームアップ時間（デフォルト `5.0`）
- `--lead-ms <ms>`: 撮影開始の共通目標時刻までのリード時間（デフォルト `200`）
- `--no-mask`: V4L2 ホットピクセルマスクを無効化

### 実行中のキー操作（親ラズパイのみ）

- **`Enter`**: 次のクラスの `.raw` ペアを 2.5 秒撮影
- **`/` + `Enter`**: 直前の撮影を **Master・Slave 両方から削除** して同じ試行番号をやり直し
- **`q` + `Enter` / `Ctrl+C`**: 両側のホットピクセルマスクを解除し、ストリームを停止して終了

---

## 4. 16.777 秒（EVT3 24bit タイムスタンプ境界）への対策

GenX320 の EVT3 フォーマットはハードウェア時刻を 24bit（`2^24 us = 16,777,216 us ≒ 16.777 秒`）で表現するため、カメラを連続稼働させると約 16.777 秒ごとにタイムスタンプが `0` に折り返します。本プログラムでは **2段階の対策** を行っています。

1. **撮影開始時刻のガードバンド回避（自動遅延）**  
   Master が次の撮影開始時刻 `t_start` を決める際、`t_start` が 16.777 秒の折り返し境界付近（境界前 600ms ～ 境界後 300ms）に重なる場合、自動的に折り返し通過後の安全な位置まで開始をずらします。これにより Wi-Fi 遅延があっても Master/Slave のファイル先頭が境界を跨ぎにくくなります。
2. **`.sync.json` サイドカー記録 ＆ CSV 後処理補正**  
   各試行の `disgust_000.raw` に対応して Master 側に `disgust_000.sync.json` を出力し、各ファイルの先頭 `EVT_TIME_HIGH` が属するラップ番号（`start_wrap_loop`）と差分 `wrap_loop_diff` を記録します。万が一境界を跨いだ場合でも、後述の `align_stereo_csv.py` で正確に整合できます。

---

## 5. Slave データの回収とデコード・時刻整合

撮影中は Wi-Fi 負荷や取りこぼしを避けるため各ラズパイのローカルに保存します。撮影終了後、親ラズパイ（または解析 PC）から回収してください。

```bash
# 1. Slave 側の .raw ファイルを回収し、Master 側とのペア過不足を確認
./scripts/collect_slave_data.sh \
  --slave-host <子PiのIP> \
  --user <SSHユーザー名> \
  --remote-dir ~/recordings_slave \
  --local-dir ./recordings_slave \
  --master-dir ./recordings_master

# 2. 各 .raw を metavision_evt3_raw_file_decoder で CSV 化
for f in ./recordings_master/*.raw; do
  metavision_evt3_raw_file_decoder "$f" "./csv_master/$(basename "${f%.raw}.csv")"
done
for f in ./recordings_slave/*.raw; do
  metavision_evt3_raw_file_decoder "$f" "./csv_slave/$(basename "${f%.raw}.csv")"
done

# 3. ラップ境界補正 + 共通時間区間の切り出し（一括処理）
python3 scripts/align_stereo_csv.py \
  --master-dir ./csv_master \
  --slave-dir ./csv_slave \
  --sync-dir ./recordings_master \
  --out-dir ./csv_aligned \
  --zero-origin
```

`--zero-origin` を付けると、Master・Slave 双方から**まったく同じ共通開始時刻 `common_start_us`** を減算した 0 始まりの同期済み CSV（`./csv_aligned/master/*.csv` と `./csv_aligned/slave/*.csv`）が出力されます。

# 001　環境ノイズ抑制（エアコン音・PCブーン音除去）

関連 ADR: [ADR-001](../adr/001_multiband_lr4_ambient_noise_suppressor.md)

## 背景と目的

ドライ音声をコンプレッサーとメイクアップゲインでブーストすると、エアコンの空調音や PC ファン・電源の「ブーン」という低域ハム音も同時に持ち上がる。別の外部ノイズ抑制プラグインを前段に挟むと、プロファイル学習時と配信時の信号条件が食い違うほか、囁き声まで削ってしまう恐れがある。

そのため、琴音内部の HPF 直後・PEQ 直前に **追加遅延ゼロの 4バンド Linkwitz-Riley (LR4) 環境ノイズ抑制器** を内蔵し、`kotone-profiler` で部屋の帯域別ノイズフロアを学習してブースト前に抑える。

## 仕様

### DSP パイプライン・信号処理

* **配置**: `Input Trim -> Voice Cleaner -> HPF -> Noise Suppressor -> 8-Band PEQ -> De-Esser -> Compressor -> Makeup Gain -> Lookahead Limiter`
* **追加遅延**: `0 ms`（合計遅延は従来の Voice Cleaner `2.0 ms` + Limiter `2.0 ms` = `4.0 ms` のまま不変）。
* **4バンド位相整合 LR4 クロスオーバー**: クロスオーバー周波数 `250 / 1000 / 3500 Hz`（低サンプルレート時は `fs * 0.4` にクランプ）。`1000 Hz` 分割後の低域側に `3500 Hz`、高域側に `250 Hz` の 2次オールパスを通し、抑制量 `0 dB` 時は全帯域フラット（`±0.05 dB` 以内）に合算される。
* **ステレオリンク・リアルタイム安全性**: 全チャンネル平均のモノラル信号で帯域エンベロープを検出し、共通ゲインを全チャンネルへ適用する。全状態は固定長メンバとして事前確保し、動的メモリ確保・ファイル I/O・ロックを一切行わない。
* **適応型ノイズフロア追従**:
  * 起動後 `30 ms` のウォームアップ完了後、`adaptive = true` 時にエンベロープがフロアを下回る場合は時定数 `150 ms` で下降、定常ノイズ変動内（`+6 dB` 以内）または無音時は `4000 ms` で上昇追従する。
  * あわせて `1.0 s` 窓の最小値統計（1 窓あたり最大 `+10 dB`）でフロアを更新し、エアコン起動時やコールドスタート時でも中域 SNR によるハングオーバー固着（デッドロック）を防ぐ。
  * 各帯域のフロアは `[-90.0, -20.0] dBFS` にクランプする。
* **音声連動ソフトニー減衰**:
  * 中域バンド（`250-1000 Hz` / `1000-3500 Hz`）の SNR が `threshold_margin_db + 6.0 dB` を超えた発話中はハングオーバー（`hangover_ms`）の間、各帯域の最大減衰量を `65%` に抑えて声の倍音を保護する。
  * 無音区間では幅 `8 dB` の smoothstep ソフトニーで `max_reduction_db` まで滑らかに減衰する。

### スキーマ `1.2.0`・互換性・UI

| フィールド | 範囲 / 既定値 | 備考 |
| --- | --- | --- |
| `dsp_params.noise_suppressor.enabled` | `bool`（既定 `false`） | 欠落時（`1.0.0` / `1.1.0`）は無効で後方互換維持 |
| `dsp_params.noise_suppressor.adaptive` | `bool`（既定 `true`） | 適応型フロア追従の有効/無効 |
| `dsp_params.noise_suppressor.max_reduction_db` | `0.0〜36.0`（既定 `18.0`） | `mix_percent` と UI スライダーで乗算スケール |
| `dsp_params.noise_suppressor.threshold_margin_db` | `0.0〜24.0`（既定 `6.0`） | フロアからのソフトニー中心マージン |
| `dsp_params.noise_suppressor.attack_ms` | `5.0〜500.0`（既定 `60.0`） | 減衰側（閉じる方向）の時定数 |
| `dsp_params.noise_suppressor.release_ms` | `1.0〜100.0`（既定 `8.0`） | 復帰側（開く方向）の時定数 |
| `dsp_params.noise_suppressor.hangover_ms` | `0.0〜500.0`（既定 `100.0`） | 発話後の保護保持時間 |
| `dsp_params.noise_suppressor.band_floor_dbfs[4]` | `-90.0〜-20.0`（既定 `[-55, -58, -60, -62]`） | プロファイラー入力基準。実行時に `input_gain_db` 分シフト |
| `ui_overrides.noise_suppression_amount_percent` | `0.0〜100.0`（既定 `100.0`） | OBS UI スライダー（`0%` で減衰量 `0 dB`） |

* **内蔵プリセット**: `neutral_safe` は無効、`clear_broadcast` は有効（`18.0 dB` / margin `6.0 dB`）、`warm_podcast` は有効（`12.0 dB` / margin `5.0 dB`）。
* **OBS UI / ローカライズ**: `環境ノイズ抑制量 (エアコン・PC音等)`（`en-US`: `Ambient Noise Suppression`）スライダー（`0〜100%`）を追加。
* **Python `kotone-profiler`**: `noise.py` に C++ と同一の LR4 4バンド分割（NumPy 版＋標準ライブラリフォールバック）を実装。無音フレームが 10 フレーム以上あれば各帯域の中央値、未満なら全体の 10 パーセンタイルを `band_floor_dbfs` として記録する。環境ノイズが高い場合（`noise_floor_dbfs > -50 dBFS`）は `clear_broadcast` を `22.0 dB`、`natural_flat` を `18.0 dB` に強化する。

## 受け入れ基準とテスト設計

- [x] T1　抑制量 `0 dB` のとき、`100 Hz〜8 kHz` で LR4 4バンド合算特性が `±0.05 dB` 以内に収まる（`noise_suppressor_lr4_flat_summation`）。
- [x] T2　PC ハム音（`120 / 240 Hz`）＋広帯域エアコンノイズを含む無音区間で `12 dB` 以上の減衰が得られる（`noise_suppressor_ac_and_pc_hum_attenuated`）。
- [x] T3　有声区間が `±0.5 dB` 以内で保持され、発話終了後の無音区間が再び `12 dB` 以上減衰する（`noise_suppressor_speech_preserved_and_silence_reattenuated`）。
- [x] T4　コールドスタート（初期フロア `-70 dBFS`）から `-42 dBFS` の定常ノイズを入力してもデッドロックせず適応追従する（`noise_suppressor_adaptive_floor_tracks_noise_up`）。
- [x] T5　`input_gain_db` 追従、UI スライダー（`0% / 80%`）・`mix_percent` スケーリング、スキーマ `1.0.0 / 1.1.0` 後方互換、`1.2.0` 往復シリアライズ、境界クランプ、`8k〜192kHz` 有限出力を満たす（`noise_suppressor_input_gain_amount_and_mix_scaling`, `noise_suppressor_json_compat_roundtrip_and_clamp`, `noise_suppressor_engine_finite_at_all_sample_rates`）。
- [x] T6　Python `kotone-profiler` が PC ハム音＋エアコンノイズから低域帯域フロアの上昇を正確に学習し、NumPy 版と標準ライブラリ版が `0.5 dB` 以内で一致する（`test_noise_band_floors_detect_pc_hum_and_ac`, `test_noise_bands_stdlib_fallback_matches_numpy`）。
- [x] T7　生成した `1.2.0` プロファイル JSON が C++ `kotone_tests --verify-profile` を通過する（`test_noise_profile_passes_cpp_verify`）。

対象ファイル: `plugin/include/kotone/noise_suppressor.hpp`, `plugin/src/dsp/noise_suppressor.cpp`, `plugin/tests/test_noise_suppressor.cpp`, `profiler/kotone_profiler/noise.py`, `profiler/tests/test_noise.py`。

# Phase 01: 環境ノイズ抑制（エアコン音・PCブーン音除去）

* **レビュー**: light
* **テスト**: small

## 1. 参照ドキュメント

* `docs/specs/001_ambient_noise_suppressor.md`
* `docs/adr/001_multiband_lr4_ambient_noise_suppressor.md`
* `docs/01_project_overview.md` / `docs/02_data_modeling.md` / `docs/03_architecture.md`

## 2. 実装タスク

1. `plugin/include/kotone/biquad.hpp` / `plugin/src/dsp/biquad.cpp`: `lowpass()` / `allpass()` 係数生成を追加。
2. `plugin/include/kotone/dsp_types.hpp` / `plugin/src/dsp/dsp_types.cpp`: `kSchemaVersion` を `"1.2.0"` へ更新し、`NoiseSuppressorParams`・`UiOverrides::noise_suppression_amount_percent`・境界クランプを追加。
3. `plugin/include/kotone/noise_suppressor.hpp` / `plugin/src/dsp/noise_suppressor.cpp`: 追加遅延ゼロ・位相整合 4 バンド LR4 環境ノイズ抑制（最小値統計付き適応フロア追従・音声連動 65% 上限・smoothstep ソフトニー）を実装し、`CMakeLists.txt` と `dsp_engine.hpp/.cpp` に統合。
4. `plugin/src/profile/profile_loader.cpp`: スキーマ `1.2.0` のパース/シリアライズ（`1.0.0 / 1.1.0` 後方互換維持）と内蔵プリセット更新。
5. `plugin/src/obs/kotone_filter.cpp` / `plugin/data/locale/{ja-JP,en-US}.ini`: `環境ノイズ抑制量 (エアコン・PC音等)` スライダーを追加。
6. `profiler/kotone_profiler/{noise,analyzer,optimizer,cli}.py`: C++ と同一の 4 バンド LR4 ノイズフロア推定（NumPy + 標準ライブラリフォールバック）を実装。
7. `plugin/tests/test_noise_suppressor.cpp` / `profiler/tests/test_noise.py` を追加し、既存スキーマ期待値と設計書・`README.md` を更新。

## 3. 完了条件

* 仕様書 `docs/specs/001_ambient_noise_suppressor.md` の `T1`〜`T7` がすべて通過すること。
* `ctest --test-dir build -C Release --output-on-failure`（C++ 単体テスト全 30 ケース）が成功すること。
* `pytest profiler/tests`（Python プロファイラー全 23 ケース）が成功すること。
* `python scripts/check.py lint` の静的規約監査および `clang-format --dry-run --Werror` が通過すること。

## 4. 完了時の出力

完了済み（2026-12-23）。C++ 単体テスト 30/30・Python テスト 23/23・静的規約監査・`clang-format` すべて通過。`prompts/phases/completed.json` に記録済み。

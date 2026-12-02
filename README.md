# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 16 Open-World Engine (`0.16.0-phase16`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v17）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 16 実装済みコア機能（`0.16.0-phase16`）
- **冪等 `GpuBudgetTracker` ゼロリーク解放＆`kFramesInFlight=2` 退避検疫（`Q129:A`, `Q130:A`）**：`VulkanTbdrRenderer` と `VulkanGeometryArena` の全 GPU 予算予約を `GpuBudgetTracker` 経由へ統一し、`shutdown()` および初期化途中失敗ロールバック時に全カテゴリを冪等解放（`surfaceDestroyed/Created`・`DEVICE_LOST` 反復時の予算リークを排除）。`GeometryArenaPlanner` と `ArenaBlasBudgetPlanner` に追加 VRAM ゼロの `kQuarantineFrames = 2` 退避検疫（`retiredAtFrame`）を導入し、Frame `N-1` 実行中の頂点・BLAS 領域への同一フレーム DMA／再構築上書き競合を遮断。
- **オーバーフロー不能・完全フェイルクローズ glTF 2.0 厳格パーサ＆`RYKC` コライダ幾何不変条件（`Q127:A`, `Q128:A`）**：`asset_loader.cpp` の頂点属性・インデックス読取を全 64-bit オーバーフロー検査＋`bufferView`/`buffer` 二重境界検証＋`std::isfinite`＋`NORMAL` 数一致＋`maxIndices` DoS 上限＋`TG3_MODE_TRIANGLES`/`TG3_TYPE_SCALAR`/`byteStride == 0`/`% 3 == 0`/`UNSIGNED_BYTE`/`16`/`32` 全対応＋範囲外インデックス 1 件での即時フェイルクローズへ刷新。`world_streamer.cpp` の `RYKC` チャンク検証にコライダ全座標 `std::isfinite`＋`min <= max`＋`indexCount % 3 == 0` を追加。
- **Android 16 準拠ゼロ終端アクティブブレーキ・ハプティクス＋`HapticsRateLimiter`＆`post_agx_hdr.frag` 先行 `NaN` 防火壁（`Q131:A`）**：`HapticsEngine` の `BasicEnvelopeBuilder` を終端強度 `0.0f`（各区間 `>= 20ms`）へ準拠修正し、`HapticsRateLimiter`（チャネル別クールダウン `75ms`/`50ms`/`30ms`＋`Float.isFinite` 防御）で連続衝突時の Binder IPC スパムと `NaN` 例外を防止。`shaders/post_agx_hdr.frag` の HDR タップ・反射・フォグ・ブルーム・自動露出 SSBO を `clamp()` 前の `isnan`/`isinf` 防火壁で保護。
- **Phase 1〜15 基盤継承**：Per-Swapchain-Image Present Semaphore、ゼロ汚染 SGSR 2.0/TAAU リセット、自己検証型 `RYKPSO1` PSO キャッシュ封筒、Android 17 二段階 `onTrimMemory(20/40)`、`DeviceLostRecoveryController`、JNI 入力サニタイズ、正式 CMake Validation/APA オプション、Top-32 動的ライト選別、`AsyncSaveDispatcher` FIFO、Save v4＋単調 `"RGEN"` ロック、16KB ELF/`GNU_RELRO`。

## ビルド＆全 5 品質ゲート検証
```bash
./scripts/verify_all.sh
```

## 実機 POCO F7（Android 16〜17+）自動計測＆APA Perfetto トレース
```bash
./scripts/device_bench_poco_f7.sh --apk build/direct-apk/RyokuenHorizon-debug.apk --perfetto --enforce-budget
```

## Android 17 APK Signature Scheme v3.2（古典＋`ML-DSA-65`）環境診断
```bash
./scripts/sign_apk_v32_pqc.sh --check-env
```
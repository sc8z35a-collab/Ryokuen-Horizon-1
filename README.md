# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 15 Open-World Engine (`0.15.0-phase15`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v16）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 15 実装済みコア機能（`0.15.0-phase15`）
- **Vulkan スワップチェーン同期準拠・ゼロ汚染時間履歴リセット＆RT Arena BLAS スクラッチ二重化（`Q122:A`）**：Khronos 公式 Swapchain Semaphore Reuse 仕様に従い `renderFinishedSems_` をスワップチェーン画像数分確保・`imageIndex` 添字へ移行。`shouldResetTemporalUpscaleHistory()` でリサイズ／SGSR2↔TAAU 切替／8m 超テレポート／急旋回を検知し、`shaders/sgsr2_upscale.comp` でリセット時 `PrevHistoryOutput` 参照と `mix()` を短絡して未初期化 VRAM 由来 `NaN * 0.0` 汚染を排除。`vk_raytracing.cpp` の Arena BLAS スクラッチバッファを `kFramesInFlight` 二重化。
- **マニフェスト連動・自己検証型 `RYKPSO1` PSO キャッシュ封筒（`Q123:A`）**：`pso_cache_envelope.hpp` が 32B `VkPipelineCacheHeaderVersionOne`（`vendorID`/`deviceID`/`pipelineCacheUUID`）および `integrity.sha256` ダイジェスト連動 FIPS 180-4 SHA-256 を定数時間検証し、OTA ドライバ更新・シェーダ更新・破損キャッシュを `vkCreatePipelineCache` 呼出前にフェイルクローズ破棄してクリーン再構築。
- **Android 17 二段階 `onTrimMemory(20/40)`・有限指数バックオフ `DeviceLostRecoveryController`・JNI 信頼境界サニタイズ＆正式 CMake オプション（`Q124:A`, `Q125:A`）**：`TRIM_MEMORY_UI_HIDDEN (20)`（キャッシュ解放＋PSO 先行保存・品質維持）と `TRIM_MEMORY_BACKGROUND (40+)`（積極解放＋スクラッチ収縮＋`RenderGraphGovernor` 降格）を分離。`VK_ERROR_DEVICE_LOST` 復帰を最大 3 回（`0.5s→1.5s→4.0s`）＋永久セーフ停止＆テレメトリ `DevLostRec=n/3` へ制限し、`nativeSetInput` 入口で全 `jfloat` を `std::isfinite`/範囲クランプ、`CMakeLists.txt` に正式な `RYOKUEN_ENABLE_VK_VALIDATION` / `RYOKUEN_ENABLE_APA_MARKERS` オプションを定義。
- **Phase 1〜14 基盤継承**：固定スタック Top-32 動的ライト選別＆2.4x ブレーキ灯フレア＋歩行者回避骨格、単一スレッド FIFO `AsyncSaveDispatcher`、Android 17 QPR2 `ApplicationExitInfo` 自己診断、ゲームパッドトリガー/D-Pad＋デスクトップキーボード統合、Save Schema v4＋単調 `"RGEN"` 昇格ロック、動的 SSR `[4..32]`、Triangular-PDF OLED ディザ、GGX Ray-Query、AAudio `EXCLUSIVE`→`SHARED`、16KB ELF/`GNU_RELRO`。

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
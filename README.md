# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 17 Open-World Engine (`0.17.0-phase17`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v18）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 17 実装済みコア機能（`0.17.0-phase17`）
- **クラッシュ整合 `KeystoreSaveVault` ＆ 有界スロット集約 `AsyncSaveDispatcher`（`Q132:A`, `Q133:A`）**：`KeystoreSaveVault` の全置換を POSIX `Files.move(..., ATOMIC_MOVE, REPLACE_EXISTING)`＋親ディレクトリ `FileChannel.force(true)` へ刷新し、`commitBlobAtomic()` で `primary -> backup.tmp -> fsync -> ATOMIC_MOVE(backup) -> dir fsync -> ATOMIC_MOVE(primary) -> dir fsync` を採用してプライマリ／バックアップ欠落窓ゼロと `.gen` 書込失敗伝播（`[SAVE:ERR]`）を達成。`AsyncSaveDispatcher` を `MAX_PENDING_SLOTS = 16` の有界・同一スロット最新スナップショット集約（coalescing）＋別スロット厳格 FIFO 単一ワーカーへ刷新し、ストレージ停滞時の無制限ヒープ膨張を排除。
- **RenderGraph `RenderTargets` 全量予算計上・物理エイリアシング安全化＆熱スキップ読取遮断（`Q134:A`）**：`VulkanTbdrRenderer` に `swapchainBudgetTracker_` と `GpuImageResource::allocatedBytes`（Lazy 割当は `0B` 扱い）を導入し、14 本の永続 RenderGraph 画像＋`PhysicalAliasPool` 全量を `MemoryCategory::RenderTargets` へ計上・リサイズ/終了時に冪等解放。`vk_memory_pool.cpp` に 64-bit オーバーフロー検証と任意アライメント fallback 整列保証を追加し、`shaders/post_agx_hdr.frag` で熱縮退スキップされた物理エイリアス対象（GTAO/反射/Froxel/Bloom）のテクスチャ読取自体を重みゲートで完全遮断。
- **Wait-Free 3 スロット `TripleBuffer<SpatialAudioParams>` ＆ 時間的シェーダ `NaN/Inf` 防火壁（`Q135:A`, `Q136:A`）**：新規 `core/triple_buffer.hpp` によりゲームスレッド書込と AAudio RT コールバック読取のスロット競合（Torn-Read）を構造的に完全排除。さらに `shaders/reflection_denoise.comp`・`shaders/taau_fallback.comp`・`shaders/volumetric_fog.comp` の全時間的蓄積パスに `clamp()` 前 `isnan`/`isinf` 防火壁を追加し、歴史バッファへの `NaN` 永続汚染を遮断。
- **Phase 1〜16 基盤継承**：冪等 `GpuBudgetTracker`、`kFramesInFlight=2` Arena/BLAS 退避検疫、厳格 glTF 2.0＆`RYKC` 検証、Android 16 ゼロ終端ハプティクス＋`HapticsRateLimiter`、Per-Swapchain-Image Present Semaphore、`RYKPSO1` PSO 封筒、Android 17 `onTrimMemory(20/40)`、`DeviceLostRecoveryController`、Save v4＋単調 `"RGEN"` ロック、16KB ELF/`GNU_RELRO`。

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
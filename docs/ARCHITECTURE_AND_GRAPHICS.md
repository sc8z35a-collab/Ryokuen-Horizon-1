# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 16）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.16.0-phase16`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・起動完全性ログ（`RyokuenVkCtx`）・フレーム時間・APA トレース・熱・`REASON_MEMORY_LIMITER` / `REASON_LOW_MEMORY` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan/glTF 一次仕様（`[確認済]`）
- **Android Developers — Android haptics API reference ＆ Create custom haptic effects（2026-10-26 / 2026-11-10 更新、`2026-12-02` 確認）**：`BasicEnvelopeBuilder` は開始・終了強度 `0.0f` を必須とし非ゼロ終端で `IllegalStateException` を送出、ゼロ終端により LRA 共振防止とアクティブブレーキが有効化される（最小制御点間隔 `20ms`）。
- **Khronos glTF 2.0 Specification（`2026-12-02` 確認）**：`mesh.primitive.indices` は `SCALAR` 型の `UNSIGNED_BYTE` / `UNSIGNED_SHORT` / `UNSIGNED_INT` を取り、インデックス参照 `bufferView` に `byteStride` を定義してはならない（`MUST NOT`）。
- **Khronos Vulkan Guide — Swapchain Semaphore Reuse ＆ `VkPipelineCacheHeaderVersionOne`（`2026-12-02` 確認）**：`vkQueuePresentKHR` 待機セマフォはスワップチェーン画像数分確保し `imageIndex` 添字で参照すること。PSO キャッシュ先頭 32 バイトを物理デバイス UUID と照合可能。
- **Android Developers — Optimize bitmap memory（2026-11-25 更新）＆ Monitor memory usage（2026-11-20 更新、`2026-12-02` 確認）**：`TRIM_MEMORY_UI_HIDDEN (20)` / `TRIM_MEMORY_BACKGROUND (40)` の 2 段階解放および `ApplicationExitInfo`（`REASON_LOW_MEMORY` / `REASON_MEMORY_LIMITER`）監視。

---

## 2. Phase 16 ゼロリーク予算管理・In-Flight 退避検疫・厳格アセット/ハプティクス基盤

```mermaid
flowchart LR
    A["DesktopGamepadInputMapper + HapticsRateLimiter (Zero-End Active Braking)"] --> B["Strict glTF 2.0 + RYKC Collider Invariant Gate"]
    B --> C["GpuBudgetTracker (Idempotent Release + Init Rollback) + RYKPSO1 PSO Cache"]
    C --> D["GeometryArena & ArenaBLAS (kFramesInFlight=2 Quarantine) -> 4-CSM + DynSSR/RT"]
    D --> E["Zero-Poison SGSR2/TAAU -> post_agx_hdr Pre-Clamp NaN Firewall -> Per-Image Semaphores"]
```

### 2.1 冪等 `GpuBudgetTracker` ＆ `kFramesInFlight=2` 退避検疫（`Q129:A`, `Q130:A`）
- [`GpuBudgetTracker`](../app/src/main/cpp/core/memory_budget.hpp) を [`VulkanTbdrRenderer`](../app/src/main/cpp/graphics/vk_device_context.cpp) と [`VulkanGeometryArena`](../app/src/main/cpp/graphics/vk_geometry_arena.cpp) に組み込み、全 5 箇所の GPU 予算予約を自己記録。`shutdown()` および初期化途中失敗時のロールバックで全カテゴリを冪等解放し、バックグラウンド復帰や `DEVICE_LOST` 復帰反復時の予算残高リークを排除。`VkApplicationInfo` も `0.16.0` へ同期。
- [`GeometryArenaPlanner`](../app/src/main/cpp/graphics/vk_geometry_arena.cpp) および [`ArenaBlasBudgetPlanner`](../app/src/main/cpp/graphics/vk_raytracing_plan.hpp) に `kQuarantineFrames = 2`（`retiredAtFrame`）退避検疫を導入し、退避・無効化されたスロットを 2 フレーム間再利用禁止とすることで追加 VRAM ゼロのまま Frame `N-1` 実行中の DMA / RT BLAS 上書き競合を遮断。

### 2.2 オーバーフロー不能 glTF 2.0 厳格パーサ＆`RYKC` コライダ幾何検証（`Q127:A`, `Q128:A`）
- [`loadGltfFromMemoryStrict`](../app/src/main/cpp/assets/asset_loader.cpp) で 64-bit `checkedAddU64` / `checkedMulU64`、`bufferView`/`buffer` 二重境界検証、全 `POSITION`/`NORMAL` の `std::isfinite`＋数一致、`TG3_MODE_TRIANGLES`・`TG3_TYPE_SCALAR`・`ibv.byte_stride == 0`・`% 3 == 0`・`maxIndices` DoS 上限・`UNSIGNED_BYTE`/`16`/`32` 全対応、範囲外インデックス 1 件での即時フェイルクローズを実装。
- [`WorldStreamer::validateAndDeserializeChunk`](../app/src/main/cpp/world/world_streamer.cpp) に `indexCount % 3 == 0` と全 `AabbCollider` の有限性・`min <= max` 順序検証を追加。

### 2.3 Android 16 ゼロ終端ハプティクス・`HapticsRateLimiter`・`post_agx_hdr.frag` 先行 `NaN` 防火壁（`Q131:A`）
- [`HapticsEngine.java`](../app/src/main/java/com/ryokuen/horizon/haptics/HapticsEngine.java) の `playGearShiftPulse()` を 3 制御点（終端強度 `0.0f`・全区間 `>= 20ms`）へ準拠修正し、純粋 JVM テスト可能な [`HapticsRateLimiter.java`](../app/src/main/java/com/ryokuen/horizon/haptics/HapticsRateLimiter.java)（チャネル別クールダウン `75ms`/`50ms`/`30ms`＋`Float.isFinite` 強度正規化）を接続。
- [`shaders/post_agx_hdr.frag`](../shaders/post_agx_hdr.frag) に `safeFiniteRgb` / `safeFiniteRgba` と `uExposure.adaptedExposure` / `uPost.exposureScale` の `clamp()` 前 `isnan`/`isinf` 検査を導入。

---

## 3. セキュリティ・耐障害性ベースライン監査（Phase 16 強化済）

| 監査軸 | Phase 16 実装 | 脅威・障害対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **厳格アセット／チャンク信頼境界（`Q127:A`, `Q128:A`）** | オーバーフロー不能 glTF 2.0 厳格パーサ（`maxIndices`・`byteStride == 0`・範囲外即時拒否・有限性）＋`RYKC` コライダ有限・`min <= max` 検証＋29 資産定数時間 SHA-256。 | 悪意ある GLB による整数オーバーフロー・OOB 読取・巻き順崩壊・反転/`NaN` AABB による物理破綻を防止。 |
| **GPU 同期・予算整合・シェーダ数値防御（`Q129:A`–`Q131:A`）** | `GpuBudgetTracker` 冪等解放＆ロールバック＋Arena/BLAS 2 フレーム退避検疫＋Per-Swapchain-Image Present Semaphore＋SGSR2 リセット短絡＋`post_agx_hdr.frag` 先行 `NaN` 防火壁＋`RYKPSO1` PSO 封筒。 | 再初期化反復による偽 OOM トリム、In-Flight DMA/RT 競合、プレゼン同期違反、未初期化/露出 `NaN` 画面汚染を防止。 |
| **OS ライフサイクル・Binder IPC・非同期セーブ整合** | `HapticsEngine` ゼロ終端アクティブブレーキ＋`HapticsRateLimiter`＋`onTrimMemory(20/40)`＋`DeviceLostRecoveryController`＋JNI 入力サニタイズ＋単一 FIFO `AsyncSaveDispatcher`＋Save v4＋単調 `"RGEN"` ロック。 | Android 16 エンベロープ例外、高頻度 Binder IPC スパム、GPU 異常無限スピン、UI スレッド `fsync` ANR、セーブ改ざんを防止。 |
| **16KB ELF ＆ ビルド再現性** | 正式 CMake Validation/APA オプション＋16KB `PT_LOAD`/`GNU_RELRO`＋`llvm-strip` 分離シンボル＋CycloneDX 1.5 SBOM v17。 | ビルドフラグ無視ドリフト、16KB 端末起動不能、本番シンボル露出を防止。 |

---

## 4. 5 段階自動品質ゲート＋実 Host JVM 総合検証＋APA 実機ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証（先行 `NaN` 防火壁済み `post_agx_hdr.frag` 含む）＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 16 新規 3 スイート：`GpuBudgetTracker` 100 回ライフサイクル＆ロールバック、GeometryArena/ArenaBLAS 2 フレーム退避検疫、厳格 glTF 2.0 `UNSIGNED_BYTE`/OOB/`byteStride`/`NaN`/不整合 `NORMAL`＆`RYKC` 反転/`NaN` コライダ拒否を含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.16.0-phase16` Debug/Stripped Release APK・分離シンボル生成＋実 Host JVM 総合検証（`HapticsRateLimiter` 含む）＋正式 CMake オプション `-DRYOKUEN_ENABLE_VK_VALIDATION=ON -DRYOKUEN_ENABLE_APA_MARKERS=ON` ビルド＆リンクシンボル検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

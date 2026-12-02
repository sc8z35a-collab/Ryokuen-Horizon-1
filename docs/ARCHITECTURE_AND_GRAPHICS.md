# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 18 Final）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.18.0-phase18`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・起動完全性ログ（`RyokuenVkCtx`）・フレーム時間・APA トレース・熱・`REASON_MEMORY_LIMITER` / `REASON_LOW_MEMORY` を再現計測する）

### 1.2 対象 OS・SDK・Vulkan・POSIX/FS 一次仕様（`[確認済]`）
- **Khronos Vulkan Specification — `VkPhysicalDeviceAccelerationStructurePropertiesKHR::minAccelerationStructureScratchOffsetAlignment`（`2026-12-02` 確認）**：`vkCmdBuildAccelerationStructuresKHR` に渡すスクラッチ BDA はデバイス要求値（最大 `256B` 必須上限）の整数倍でなければならず（`VUID-vkCmdBuildAccelerationStructuresKHR-pInfos-03804`）、TLAS インスタンス配列 BDA は `16B` 整列が必須（`https://docs.vulkan.org/spec/latest/chapters/accelstructures.html`）。
- **Android Developers — `ProfilingManager`（2026-11-04 / 2026-11-18 更新）＆ `ApplicationExitInfo`（2026-10-28 更新、`2026-12-02` 確認）**：`ProfilingManager` リスナーは供給 `Executor` 上で発火し、Activity 破棄前の明示解除が必須。`ApplicationExitInfo` は `getTimestamp()` による鮮度判定および `!ActivityManager.isLowMemoryKillReportSupported()` 端末での `REASON_SIGNALED`＋`SIGKILL(9)` フォールバック判定が公式推奨。
- **Khronos Vulkan Specification — Resource Memory Aliasing / `VkImageLayout` / Synchronization（`2026-12-02` 確認）**：時間的エイリアシング共有イメージへの別書込後は旧内容が未定義（poisoned）となるため、熱縮退スキップ対象の読取遮断と `VK_IMAGE_LAYOUT_UNDEFINED` 破棄遷移を必須とする。
- **POSIX / Linux（`ext4`/`f2fs`）クラッシュ整合性一次論文（`2026-12-02` 確認）**：Mohan et al., OSDI '18 および Bornholt et al., Ferrite — 原子的置換には事前 `unlink` 禁止、一時ファイル `fsync()`、原子的 `rename()`、および親ディレクトリ `fsync()` が必須。

---

## 2. Phase 18 最終アーキテクチャ（ライフサイクル安全化・RT 整列契約・厳密 RenderGraph・Flat ECS）

```mermaid
flowchart LR
    A["MainActivity (MainExecutor ProfilingManager + unregister before nativeDestroy)"] --> B["AnomalyProfilerBridge (24h Recency + SIGKILL) -> RenderGraphGovernor (60s Recovery Lease)"]
    B --> C["RenderGraph Compiler (Multi-Writer RAW/WAR/WAW + Uninit/Overflow Fail-Closed)"]
    C --> D["VulkanRayQueryContext (minScratchAlign Contract + rtBudgetTracker_ 0-Leak)"]
    D --> E["Zero-Node Flat Sparse-Set ECS (UINT32_MAX Retire + Reverse-Safe each) + Strict Manifest/NaN Firewalls"]
```

### 2.1 `ProfilingManager` 主スレッド直列化・明示解除 ＆ 24 時間鮮度・`SIGKILL`・60 秒回復リース（`Q137:A`）
- [`AnomalyProfilerBridge.java`](../app/src/main/java/com/ryokuen/horizon/telemetry/AnomalyProfilerBridge.java) の `ProfilingManager` コールバックを `context.getMainExecutor()` へ直列化し、[`MainActivity.java`](../app/src/main/java/com/ryokuen/horizon/MainActivity.java) の `onDestroy()` にて `nativeDestroy(engineHandle)` 呼び出し前に `anomalyProfilerBridge.unregister(this)` を必ず実行してクロススレッド native UAF および Activity リークを遮断。
- `classifyExitReason(...)` へ 24 時間鮮度ウィンドウ（`DEFAULT_MAX_EXIT_AGE_MS`）と `!ActivityManager.isLowMemoryKillReportSupported()` 端末向け `REASON_SIGNALED`＋`SIGKILL(9)` 判定を追加。[`render_graph_governor.hpp`](../app/src/main/cpp/core/render_graph_governor.hpp) に 60 秒連続 Nominal＋メモリ使用率 `<72%` で安全モードを自動解除する時間有界回復リースを導入。

### 2.2 `VK_KHR_acceleration_structure` スクラッチ整列契約 ＆ RT 予算全量計上（`Q139:A`）
- [`vk_raytracing_plan.hpp`](../app/src/main/cpp/graphics/vk_raytracing_plan.hpp) にホスト検証可能な `normalizePowerOfTwoAlignment()`・`alignDeviceAddressUp()`・`computeAlignedScratchPlan()`・`computeBoundedArenaBlasBudget()` を新設。
- [`vk_raytracing.cpp`](../app/src/main/cpp/graphics/vk_raytracing.cpp) / [`vk_device_context.cpp`](../app/src/main/cpp/graphics/vk_device_context.cpp) で `minAccelerationStructureScratchOffsetAlignment` を実機クエリし、静的 BLAS・Arena BLAS・TLAS スクラッチ・TLAS インスタンス全バッファでパディング＋整列 BDA を保証。RT 全割当を `rtBudgetTracker_`（`MemoryCategory::Geometry`）へ計上し、部分初期化失敗時・終了時に 0-byte 解放。

### 2.3 複数書込 RenderGraph ＆ ゼロノード Flat Sparse-Set ECS ＆ 境界防御（`Q138:A`, `Q140:A`, `Q141:A`）
- [`render_graph.cpp`](../app/src/main/cpp/graphics/render_graph.cpp) に 64-bit `checkedAddU64` / `checkedAlignUp64`、宣言順の複数書込 RAW/WAR/WAW 依存辺、未初期化 Transient 読取のフェイルクローズ拒否、および条件付きパス読取ゲートを実装。
- [`ecs.hpp`](../app/src/main/cpp/core/ecs.hpp) を `std::vector<uint32_t> sparse` のゼロノード Flat Sparse-Set へ刷新し、`advanceEntityGenerationOrRetire()` による `UINT32_MAX` スロット永久退避、`O(1)` `aliveCount()`、および反復中 `destroy()` 安全な逆順 `each()` を実装。
- [`asset_integrity.hpp`](../app/src/main/cpp/core/asset_integrity.hpp) で厳格 64 桁小文字 hex 検証＆重複パス拒否、[`vehicle_physics.cpp`](../app/src/main/cpp/world/vehicle_physics.cpp) で `std::isfinite` 入力防火壁、[`android_bridge.cpp`](../app/src/main/cpp/platform/android_bridge.cpp) で `StreamingCache` 予算超過時フェイルクローズ退避を実装。

---

## 3. セキュリティ・耐障害性ベースライン監査（Phase 18 最終版）

| 監査軸 | Phase 18 最終実装 | 脅威・障害対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **ライフサイクル・テレメトリ境界（`Q137:A`）** | `MainExecutor` 直列化 `ProfilingManager`＋`unregister()` 先行解除＋24h 鮮度・`SIGKILL` 診断＋60s 回復リース。 | `onDestroy()` 後 Binder UAF、Activity リーク、過去 LMK による永久画質固定を防止。 |
| **クラッシュ整合＆有界セーブ境界（`Q132:A`, `Q133:A`）** | `KeystoreSaveVault` POSIX `ATOMIC_MOVE`＋親ディレクトリ `fsync`＋欠落窓ゼロ backup＋`AsyncSaveDispatcher` `MAX_PENDING_SLOTS=16` 集約 FIFO＋Save v4＋PQC v3＋単調 `"RGEN"` ロック。 | 電源断時のセーブ喪失・0-byte 化、無音フロア書込失敗、ストレージ停滞時の OOM を防止。 |
| **Vulkan RT・RenderGraph・数値防御（`Q134:A`, `Q139:A`, `Q140:A`）** | `minAccelerationStructureScratchOffsetAlignment` 整列契約＋`rtBudgetTracker_`＋`swapchainBudgetTracker_`＋複数書込 RAW/WAR/WAW 厳密 DAG＋オーバーフロー不能 `PhysicalAliasPool`＋熱スキップ読取遮断＋全時間的シェーダ `NaN/Inf` 防火壁＋2 フレーム Arena/BLAS 退避検疫＋`RYKPSO1` 封筒。 | RT スクラッチ VUID 違反、非計上 VRAM による Android 17 `REASON_MEMORY_LIMITER`、誤循環・未初期化読取、`NaN` 汚染を防止。 |
| **ECS・物理・音響・アセット境界（`Q135:A`, `Q138:A`, `Q141:A`）** | ゼロノード Flat Sparse-Set ECS＋`UINT32_MAX` 世代退避＋Wait-Free 3 スロット `TripleBuffer<SpatialAudioParams>`＋厳格小文字 hex/重複拒否 `AssetIntegrityManifest`＋`VehiclePhysics` `NaN/Inf` 防火壁＋厳格 glTF 2.0/`RYKC` 検証＋JNI サニタイザ＋`HapticsRateLimiter`。 | 世代折返しエイリアシング、反復中破壊スキップ、AAudio Torn-Read、不正マニフェスト・悪意ある GLB/入力による破綻を防止。 |
| **16KB ELF ＆ ビルド再現性** | 正式 CMake Validation/APA オプション＋16KB `PT_LOAD`/`GNU_RELRO`＋`llvm-strip` 分離シンボル＋CycloneDX 1.5 SBOM v19。 | ビルドフラグドリフト、16KB 端末起動不能、本番シンボル露出を防止。 |

---

## 4. 5 段階自動品質ゲート＋実 Host JVM 総合検証＋APA 実機ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 18 新規 4 スイート：RT スクラッチ整列契約＆16 MiB 有界 BLAS 予算、複数書込 RAW/WAR/WAW・未初期化読取・オーバーフロー拒否 RenderGraph、Flat Sparse-Set ECS 反復中 `destroy()`＆`UINT32_MAX` 世代退避、60s 回復リース・厳格 hex/重複マニフェスト・`VehiclePhysics` `NaN/Inf` 防火壁を含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.18.0-phase18` Debug/Stripped Release APK・分離シンボル生成＋実 Host JVM 総合検証（24h 鮮度・`SIGKILL`・`unregister` 含む）＋正式 CMake オプション `-DRYOKUEN_ENABLE_VK_VALIDATION=ON -DRYOKUEN_ENABLE_APA_MARKERS=ON` ビルド＆リンクシンボル検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

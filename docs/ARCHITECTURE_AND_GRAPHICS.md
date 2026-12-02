# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 17）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.17.0-phase17`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・起動完全性ログ（`RyokuenVkCtx`）・フレーム時間・APA トレース・熱・`REASON_MEMORY_LIMITER` / `REASON_LOW_MEMORY` を再現計測する）

### 1.2 対象 OS・SDK・Vulkan・POSIX/FS 一次仕様（`[確認済]`）
- **Khronos Vulkan Specification — Resource Memory Aliasing / `VkImageLayout` / Synchronization（`2026-12-02` 確認）**：時間的エイリアシングを共有する `VkImage` へ別リソースが書き込むと旧イメージ内容は未定義（poisoned）となり、スキップされたパスのエイリアス対象を参照してはならず、再描画時は `VK_IMAGE_LAYOUT_UNDEFINED` で破棄遷移する必要がある（`https://docs.vulkan.org/spec/latest/chapters/resources.html`, `https://docs.vulkan.org/refpages/latest/refpages/source/VkImageLayout.html`）。
- **POSIX / Linux（`ext4`/`f2fs`）クラッシュ整合性一次論文（`2026-12-02` 確認）**：Mohan et al., OSDI '18（`https://www.usenix.org/system/files/osdi18-mohan.pdf`）および Bornholt et al., Ferrite（`https://unsat.cs.washington.edu/papers/bornholt-ferrite.pdf`）— 電源断・カーネルクラッシュ耐性のある原子的置換には、置換先ファイルの事前 `unlink` 禁止、一時ファイルへの `fsync()`、原子的 `rename()`、および親ディレクトリへの `fsync()` が必須。
- **Android Developers — Android haptics API reference（2026-10-26 更新）＆ Khronos glTF 2.0 Specification（`2026-12-02` 確認）**：`BasicEnvelopeBuilder` 終端強度 `0.0f` 必須、glTF `indices` `bufferView` の `byteStride` 禁止。
- **Khronos Vulkan Guide — Swapchain Semaphore Reuse ＆ Android Developers `onTrimMemory(20/40)` / `ApplicationExitInfo`（`2026-12-02` 確認）**：スワップチェーン画像別 Present セマフォ、`TRIM_MEMORY_UI_HIDDEN (20)` / `TRIM_MEMORY_BACKGROUND (40)`、および `REASON_MEMORY_LIMITER` / `REASON_LOW_MEMORY`。

---

## 2. Phase 17 クラッシュ整合永続化・有界セーブ・Wait-Free 3 スロット音響・RenderGraph 安全化

```mermaid
flowchart LR
    A["Bounded Coalescing AsyncSaveDispatcher (MAX=16)"] --> B["Crash-Consistent KeystoreSaveVault (ATOMIC_MOVE + dir fsync)"]
    B --> C["Wait-Free 3-Slot TripleBuffer<SpatialAudioParams> -> AAudio RT"]
    C --> D["swapchainBudgetTracker_ (14 RG Targets + Overflow-Safe PhysicalAliasPool)"]
    D --> E["Thermal-Skipped Alias Gates (post_agx_hdr) + Temporal NaN Firewalls (Refl/TAAU/Froxel)"]
```

### 2.1 クラッシュ整合 `KeystoreSaveVault` ＆ 有界スロット集約 `AsyncSaveDispatcher`（`Q132:A`, `Q133:A`）
- [`KeystoreSaveVault.java`](../app/src/main/java/com/ryokuen/horizon/security/KeystoreSaveVault.java) に `moveAtomicReplace()`（`Files.move(..., ATOMIC_MOVE, REPLACE_EXISTING)`、置換先 `delete()` 全面排除）と `syncDirectory()`（`FileChannel.open(dir, READ)` → `force(true)`）を導入。`commitBlobAtomic()` を `tmp fsync → primary→backup.tmp fsync → ATOMIC_MOVE(backup) + dir fsync → ATOMIC_MOVE(primary) + dir fsync → boolean writeMonotonicGeneration()` へ刷新し、電源断時の 0-byte / 欠落窓と `.gen` 失敗の無音握り潰しを排除。
- [`AsyncSaveDispatcher.java`](../app/src/main/java/com/ryokuen/horizon/security/AsyncSaveDispatcher.java) の無制限 `Executors.newSingleThreadExecutor()` を、単一ワーカー＋`LinkedHashMap<String, PendingSave>`（`MAX_PENDING_SLOTS = 16`）へ置換。同一スロット連打は最新スナップショットへインプレース集約（`getCoalescedSaveCount()`）、別スロットは厳格 FIFO、16 スロット超過時はフェイルクローズで拒否し `[SAVE:ERR]` へ反映。

### 2.2 RenderGraph `RenderTargets` 全量予算計上・オーバーフロー不能エイリアシング・熱スキップ遮断（`Q134:A`）
- [`vulkan_renderer.hpp`](../app/src/main/cpp/graphics/vulkan_renderer.hpp) / [`vk_render_graph_passes.cpp`](../app/src/main/cpp/graphics/vk_render_graph_passes.cpp) / [`vk_device_context.cpp`](../app/src/main/cpp/graphics/vk_device_context.cpp) に `GpuImageResource::allocatedBytes`（Lazy 割当は `0B`）と独立 `swapchainBudgetTracker_` を追加。14 本の永続 RenderGraph ターゲット＋`PhysicalAliasPool` 全量を `MemoryCategory::RenderTargets` へ計上し、リサイズ・初期化失敗・`shutdown()` で 0-byte リーク解放（`VkApplicationInfo` `0.17.0` 同期）。
- [`vk_memory_pool.cpp`](../app/src/main/cpp/graphics/vk_memory_pool.cpp) に 64-bit `checkedAddU64` / `checkedAlignUp64` を導入し、オーバーフロー時のフェイルクローズと `alignStep` 整列済み fallback オフセットを保証。
- [`shaders/post_agx_hdr.frag`](../shaders/post_agx_hdr.frag) で `aoWeight > 0.005` / `reflectionBlend > 0.005` / `fogWeight > 0.005` / `bloomWeight > 0.005` ゲートをテクスチャサンプリング前段へ配置し、熱縮退スキップされた物理エイリアス対象を一切読取らない構造へ改修。

### 2.3 Wait-Free 3 スロット `TripleBuffer` 音響交換 ＆ 全時間的シェーダ `NaN/Inf` 防火壁（`Q135:A`, `Q136:A`）
- 新規 [`triple_buffer.hpp`](../app/src/main/cpp/core/triple_buffer.hpp)（3 スロット＋単一 `std::atomic<uint8_t>` `acq_rel` 交換）を [`SpatialAudioEngine`](../app/src/main/cpp/audio/spatial_audio_engine.hpp) に接続し、ゲームスレッドと AAudio RT コールバック間の 2 スロット Torn-Read データ競合を構造的に排除。
- [`shaders/reflection_denoise.comp`](../shaders/reflection_denoise.comp)・[`shaders/taau_fallback.comp`](../shaders/taau_fallback.comp)・[`shaders/volumetric_fog.comp`](../shaders/volumetric_fog.comp) の入力・速度・前フレーム履歴・出力に `clamp()` 前 `isnan`/`isinf` 防火壁を実装し、時間的蓄積バッファの永続 `NaN` 汚染を遮断。

---

## 3. セキュリティ・耐障害性ベースライン監査（Phase 17 強化済）

| 監査軸 | Phase 17 実装 | 脅威・障害対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **クラッシュ整合＆有界セーブ境界（`Q132:A`, `Q133:A`）** | `KeystoreSaveVault` POSIX `ATOMIC_MOVE`＋親ディレクトリ `fsync`＋欠落窓ゼロ backup＋`.gen` 失敗伝播＋`AsyncSaveDispatcher` `MAX_PENDING_SLOTS=16` 集約 FIFO＋Save v4＋PQC v3＋単調 `"RGEN"` ロック。 | 電源断時のセーブ喪失・0-byte 化、無音フロア書込失敗、ストレージ停滞時の OOM を防止。 |
| **RenderGraph 予算・エイリアシング・時間的数値防御（`Q134:A`, `Q136:A`）** | `swapchainBudgetTracker_` 全量 `RenderTargets` 計上＋オーバーフロー不能 `PhysicalAliasPool`＋`post_agx_hdr.frag` 熱スキップ読取遮断＋全時間的シェーダ `NaN/Inf` 防火壁＋2 フレーム Arena/BLAS 退避検疫＋`RYKPSO1` 封筒。 | 非計上 VRAM による Android 17 `REASON_MEMORY_LIMITER`、エイリアス未定義読取、`NaN` 歴史汚染、In-Flight 競合を防止。 |
| **リアルタイム音響並行性＆アセット信頼境界（`Q135:A`）** | Wait-Free 3 スロット `TripleBuffer<SpatialAudioParams>`＋厳格 glTF 2.0/`RYKC` 検証＋29 資産定数時間 SHA-256＋JNI サニタイザ＋`HapticsRateLimiter`。 | AAudio RT コールバックの Torn-Read 競合・ノイズ暴走、悪意ある GLB/チャンクによる OOB/物理破綻を防止。 |
| **16KB ELF ＆ ビルド再現性** | 正式 CMake Validation/APA オプション＋16KB `PT_LOAD`/`GNU_RELRO`＋`llvm-strip` 分離シンボル＋CycloneDX 1.5 SBOM v18。 | ビルドフラグドリフト、16KB 端末起動不能、本番シンボル露出を防止。 |

---

## 4. 5 段階自動品質ゲート＋実 Host JVM 総合検証＋APA 実機ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証（Phase 17 改修 4 シェーダー含む）＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 17 新規 3 スイート：`PhysicalAliasPool` 64-bit オーバーフロー拒否＆256 KiB 大アライメント、2 スレッド並行 `TripleBuffer` 50,000 回ストレステスト＆`SpatialAudioEngine`、`swapchainBudgetTracker_` 50 回リサイズ 0 リーク検証を含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.17.0-phase17` Debug/Stripped Release APK・分離シンボル生成＋実 Host JVM 総合検証（有界集約 `AsyncSaveDispatcher`＋POSIX `ATOMIC_MOVE`＆親ディレクトリ `fsync` 含む）＋正式 CMake オプション `-DRYOKUEN_ENABLE_VK_VALIDATION=ON -DRYOKUEN_ENABLE_APA_MARKERS=ON` ビルド＆リンクシンボル検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

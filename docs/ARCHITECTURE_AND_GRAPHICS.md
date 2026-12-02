# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 7）

最終検証日：2026-12-01  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.7.0-phase7`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・フレーム時間・APA トレース・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Android 17 GA（2026-06-16）＆ QPR 3 Beta 5（2026-12）**：App Bubbles / Bubble Bar / Desktop interactive PiP、`ML-DSA-65` PQC Keystore、`Safer Native DCL—C`、任意アスペクト比リサイズ（Google Play Adaptive Quality Standards 2026-11-18）、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`。
- **APK Signature Scheme v3.2（古典＋耐量子二重署名）**：Build-Tools 37+ 向け `scripts/sign_apk_v32_pqc.sh` により、ローカル Build-Tools 36.0.0 環境ではフェイルクローズ待機（`STANDBY`）、Build-Tools 37+ 環境では v3.2 二重署名へ自動切替。
- **Android Vulkan Profile 2025（AVP 2025）＆ Qualcomm タイル拡張**：`VK_KHR_dynamic_rendering_local_read`、`VK_QCOM_tile_shading`、`VK_QCOM_tile_memory_heap`（2025-05-05 仕様）、`VkPhysicalDeviceVulkan12Features::drawIndirectCount` を起動時プローブで安全に検出・制御。

---

## 2. Phase 7 モジュラー Vulkan Render Graph & 全域走破パイプライン

```mermaid
flowchart LR
    A["WorldStreamer (5 Districts / 2.25 km2 / [-735,+735])"] --> B["VulkanGeometryArena (9-Slot Device-Local + Ring DMA + 1-Draw HLOD)"]
    B --> C["Pre-Geometry Compute: 2D 16-Bone Skinning + 6-Plane Reverse-Z GPU Cull + Sky LUT"]
    C --> D["Global 4-Cascade CSM (-centerLS.z Fix) + G-Buffer (IndirectCount + Skinned Crowd)"]
    D --> E["On-Chip Deferred (LocalRead / TBDR Subpass): Unified Sky LUT IBL + Dynamic 32 Lights"]
    E --> F["Aliased Pool: Hi-Z + View-Space GTAO + CSM-Shadowed Froxel God-Rays + SSR/RT -> 3x3 Joint-Bilateral Denoise"]
    F --> G["SGSR 2.0 / TAAU -> 256-Bin GPU Auto-Exposure Reduce + Bloom -> Energy-Conserving Fresnel AgX HDR10 PQ"]
```

### 2.1 2.25 km² 全域走破・遠隔地区 4-CSM 整合・車両乗降同期（`Q77:A`）
- `graphics/csm_calculator.cpp` の `orthoVulkan` 深度範囲を `-centerLS.z - zExtent`〜`-centerLS.z + zExtent` へ修正し、原点 `~125m` 以遠で発生していたシャドウクリップ消失を解消。`[-750m, +750m]` 全域の任意地点で 4-CSM 投影中心を Vulkan `[0, 1]` NDC 中央に保持。
- `world/world_streamer.hpp` に単一境界定数 `kPlayableBoundMeters = 735.0f` を定義し、`first_person_controller.cpp`・`vehicle_physics.cpp` の旧 Phase 1 クランプ（`±142〜145m`）を撤廃。`android_bridge.cpp` に `worldRevision()` ベースのコライダキャッシュと車両乗降時の相互座標ハンドオフを実装し、`crowd_traffic_ai.cpp` が現在セルへ動的にウェイポイントと車線を追従再配置。

### 2.2 4-CSM 有影ボリュメトリック光条＋厳密逆指数 Froxel 同期＋GPU 閉ループ自動露出（`Q78:A`, `Q79:A`）
- `shaders/volumetric_fog.comp` にダブルバッファ `CsmParams` UBO と `uCsmShadowMap` を接続し、サーマル `Nominal`/`Light` ティアで 4-CSM 有影ゴッドレイ＋インターリーブド勾配ノイズによるスライスディザリングを評価（`Moderate`/`Severe` で自動スキップ）。
- `shaders/post_agx_hdr.frag` の Froxel Z 参照を厳密逆指数式 `log(clamp(linearDist, fogNear, fogMax) / fogNear) / log(fogMax / fogNear)` へ統一し、`shaders/deferred_lighting.frag` の近〜中距離二重フォグを RenderGraph 有効時（`qualityFlags & 0x100u`）に遠方スカイライン（`>155m`）のみへ限定。
- 新規 `shaders/auto_exposure_reduce.comp`（1 ワークグループ・5%〜95% トリム平均・明暗非対称時間順応・`[0.25, 4.0]` ハードクランプ）を `auto_exposure_hist.comp` の直後へ接続し、`TRANSFER -> COMPUTE -> COMPUTE -> FRAGMENT` バリア経由で `exposureStateBuffer_` を `post_agx_hdr.frag` へ直接供給（CPU リードバックゼロ）。

### 2.3 3×3 Joint-Bilateral 反射デノイザ＋エネルギー保存フレネル合成＋レンダラ構造分割（`Q80:A`, `Q81:A`, `Q82:A`）
- 新規 `shaders/reflection_denoise.comp` が深度・法線・粗さ認識の 3×3 Joint-Bilateral フィルタで half-res 1-spp SSR/RT 反射をデノイズ。生反射バッファの寿命を `[1..2]` へ短縮して `denoisedReflTex_`（`[2..8]`）を `PhysicalAliasPool` に収容し、Bloom とのメモリ再利用効率を向上。`post_agx_hdr.frag` の合成を `max()` から `uGbuf1` 粗さ・Schlick フレネル依存のエネルギー保存式へ刷新。
- 2,021 行だった `vulkan_renderer.cpp` を責務別3ユニット（`vk_device_context.cpp`・`vk_pipeline_builder.cpp`・`vulkan_renderer.cpp`）へ構造分割し、`vulkan_probe` へ `VK_QCOM_tile_memory_heap` 検出（`QTileMem`）を追加。
- Android 17 App Bubbles / PiP 向け極小サーフェス（`<64px`）および連続 `OUT_OF_DATE` ループ抑止ガード（`evaluateSwapchainResizeGuard`）と、`SaveSerializer` の NaN/Inf・`±735m` 範囲外フェイルクローズ拒否を実装。

---

## 3. セキュリティベースライン監査（Phase 7 強化済）

| セキュリティ軸 | Phase 7 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **統合アセット完全性（28 資産）** | 26 `.spv`（`auto_exposure_reduce.comp`・`reflection_denoise.comp` 追加）＋`.glb`＋`.ktx2` を起動時定数時間 SHA-256 検証（フェイルクローズ）。 | APK 再梱包・個別バイナリ差し替え防止。 |
| **セーブ境界＆耐量子保護（`Q66:A`, `Q75:A`, `Q82:A`）** | Save Vault v3（Android 17 `ML-DSA-65`＋AES-256-GCM）に加え、`SaveSerializer` 側で NaN/Inf・`±735m` 範囲外座標・異常ピッチをフェイルクローズ拒否。APK v3.2 スクリプト待機。 | 改ざんセーブによる OOB/NaN 伝播・ロールバック攻撃を防御。 |
| **Android 17 マルチウィンドウ防御（`Q82:A`）** | `<64px` App Bubble/PiP 時の描画安全スキップ・`OUT_OF_DATE` 連続再試行上限（4 回）・任意アスペクト比クランプ（`0.35..3.5`）。 | 動的リサイズ遷移時のスワップチェーン競合クラッシュを防止。 |
| **Debug 限定計装・16KB ELF** | Validation / `VK_EXT_debug_utils` は Release 除外。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番負荷・シンボル露出を最小化。 |

---

## 4. 5 段階自動品質ゲート＋APA 実機検証ハーネス
1. **Gate 1**：全 26 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB/KTX2＋PAD `#tcf_astc`/ETC2＋統合 28 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（全 5 幕走破・外縁 CSM 深度不変性・Froxel 逆指数往復誤差 `<1e-4`・GPU 自動露出トリム平均/非対称順応・エネルギー保存フレネル・`VK_QCOM_tile_memory_heap` プローブ・Android 17 リサイズガード・NaN/Inf セーブ拒否含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.7.0-phase7` Debug/Stripped Release APK・分離シンボル生成。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

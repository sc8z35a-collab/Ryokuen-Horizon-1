# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 10）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.10.0-phase10`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・フレーム時間・APA トレース・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Vulkan Descriptor Set ＆ Sync Validation 仕様（`2026-12-01` 確認）**：`vkUpdateDescriptorSets(3)`（`VUID-vkUpdateDescriptorSets-None-03047`）および LunarG Synchronization Validation（`WRITE_AFTER_READ` ハザード）に準拠し、全 CPU 更新バッファ・TLAS・コンピュートディスクリプタセットを `kFramesInFlight = 2` へ完全分離、かつ `postDescSets_[2]` を静的化。
- **SIGGRAPH 2015 Advances in Real-Time Rendering（`2026-12-02` 確認）**：Frostbite の時間的再投影（Temporal Reprojection）ボリューメトリックおよび Stochastic SSR 分散低減手法をモバイル TBDR・Zero-Reallocation DRS 境界へ適応。
- **Android 17 GA（2026-06-16）＆ QPR 3 Beta 5（2026-12）**：App Bubbles / Bubble Bar / Desktop interactive PiP、`ML-DSA-65` PQC Keystore、`Safer Native DCL—C`、任意アスペクト比リサイズ・`WindowInsets`（`displayCutout | captionBar | systemGestures`）、`density|fontScale` 設定変更継続性、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`。
- **Android NDK AAudio 切断復旧仕様（`2026-11-26 UTC` 更新）**：データコールバック方式では `AAudioStreamBuilder_setErrorCallback()` の登録と、コールバック外スレッドでの `stop/close/reopen` が必須。
- **APK Signature Scheme v3.2（古典＋耐量子二重署名）**：Build-Tools 37+ 向け `scripts/sign_apk_v32_pqc.sh` により、ローカル Build-Tools 36.0.0 環境では `STANDBY`、Build-Tools 37+ 環境で自動有効化。
- **Android Vulkan Profile 2025（AVP 2025）＆ Qualcomm タイル拡張**：`VK_KHR_dynamic_rendering_local_read`、`VK_QCOM_tile_shading`（`2025-08-13` 仕様）、`VK_QCOM_tile_memory_heap`（`2025-05-05` 仕様）、`VkPhysicalDeviceVulkan12Features::drawIndirectCount`、`VkPhysicalDeviceFeatures::textureCompressionASTC_LDR` を起動時プローブで安全に検出・制御。

---

## 2. Phase 10 モジュラー Vulkan Render Graph & Temporal パイプライン

```mermaid
flowchart LR
    A["WorldStreamer (5 Districts / 2.25 km2) + Live GPU GLB/KTX2"] --> B["VulkanGeometryArena (9-Slot Device-Local + Ring DMA + Horizon-Faded HLOD)"]
    B --> C["Stage 1 (Double-Buffered): 16-Bone Skinning + 6-Plane & Prev-HiZ Occlusion Cull + Sky LUT"]
    C --> D["Stage 2-3: Global 4-CSM + GLB Beacon + DRS TBDR G-Buffer (ASTC 4x4) + Parallax Rain & Tire Spray"]
    D --> E["Stage 4: Persistent 5-Mip RG32F Hi-Z + RG8 GTAO/ContactShadow + Temporal 3D Froxel Fog A/B"]
    E --> F["Stage 5-6: DRS SSR/Double-Buffered RT -> Temporal 3x3 Variance-Clip Denoise A/B -> SGSR 2.0 / TAAU"]
    F --> G["Stage 7-8: Unified Auto-Exposure + Bloom -> Static postDescSets_[2] (Context DoF + Rain Lens + AgX HDR10)"]
```

### 2.1 Temporal Reflection Accumulation ＋ 3×3 分散クリップ（`Q96:A`, `Q100:A`）
- `reflHistoryA_`/`reflHistoryB_`（半解像度 `RGBA16F`）を `PhysicalAliasPool` 外に永続配置し、`shaders/reflection_denoise.comp` を `(SSR vs RT) × (pingPongB 0/1)` の 4 静的ディスクリプタセットで駆動（毎フレーム `vkUpdateDescriptorSets` ゼロ）。
- `velocityTex_` による前フレーム DRS 半解像度 UV 再投影・3×3 重み付き平均／標準偏差クランプ（ゴースト抑制）・速度／粗さ応答型 EMA・DRS 変化／テレポート／急旋回時のフェイルオープン履歴リセットを 96 B `ReflDenoisePushGpu` で完結し、`denoisedReflTex_` と `reflHistory` へ二重出力する。

### 2.2 Temporal 3D Froxel Volumetric Fog 再投影（`Q97:A`, `Q100:A`）
- `froxelFogA_`/`froxelFogB_`（`160×90×32 RGBA16F`）を `PhysicalAliasPool` 外に永続二重化し、`froxelFogPipe_` を `frameSlot × dstIsB` の 4 静的セット、`postDescSets_[2]` を A/B 2 静的セットでバインド。
- `shaders/volumetric_fog.comp` が非ジッター・スライス中心ワールド座標を `prevFroxelViewProj` へ再投影し、Vulkan Pre-Rotation 0/90/180/270° 不変の `clip.w == -viewZ` による逆指数 Z 変換で前フレーム 3D 履歴と EMA 統合。`froxelUpdateDivisor > 1` 時も更新時刻同期済みの `prevFroxelViewProj_` を保持し、テレポート・急旋回・距離レンジ変更時はフェイルオープン棄却する。

### 2.3 3D 深度／高架下遮蔽視差降雨・車両タイヤ水しぶき・HLOD 地平線大気整合（`Q98:A`）
- `shaders/deferred_lighting.frag` の 2D UV 固定雨線を、3 層物理深度 `[3.8m, 9.5m, 17.5m]` のワールド方位整合視差降雨＋高架下シェルター遮蔽（`z = -55m, y < 10.5m`）へ刷新し、濡れ路面走行車両の指向性赤色テールライト後方にタイヤ水しぶきミストを重畳。
- `shaders/hlod_impostor.frag` と `deferred_lighting.frag` の遠景大気遠近を `sky_lut.comp` 地平線仰角帯へ整合させた。

### 2.4 検証済み 3-Mip KTX2/ASTC 4×4 ＆ GLB 実 GPU アップロード結合（`Q99:A`, `Q100:A`）
- `parseKtx2ImageStrict` が全 3 mip（`16×16`・`8×8`・`4×4`）のブロック数・バイト長一致・ヘッダ境界・非重複・予算上限を `CheckedBufferReader` でフェイルクローズ検証し、`VkPhysicalDeviceFeatures::textureCompressionASTC_LDR`＋`vkGetPhysicalDeviceFormatProperties` を照合の上で `asphaltDetailTex_` へ転送（非対応 GPU では 3-mip RGBA8 へ安全フォールバック）、`gbuffer_city.frag`（`set=0, binding=7`）で路面サンプリング。
- `tinygltf v3 (TG3_STRICT)` 検証済み `models/ryokuen_beacon.glb` を `beaconVertexBuffer_`/`beaconIndexBuffer_` へ実転送し、Stage 2 CSM シャドウおよび Stage 3 G-Buffer へランドマーク描画する。

---

## 3. セキュリティベースライン監査（Phase 10 強化済）

| セキュリティ軸 | Phase 10 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **統合アセット完全性＆厳格パース（29 資産）** | 27 `.spv`＋`.glb` (`TG3_STRICT`)＋3-mip `.ktx2` (`parseKtx2ImageStrict`) を起動時定数時間 SHA-256 検証＋境界検証後に GPU 転送（フェイルクローズ）。 | APK 再梱包・改ざん KTX2 オフセット／整数オーバーフロー／重複スライスによるヒープ OOB を防止。 |
| **Vulkan 同期・メモリ安全性（`Q90:A`, `Q100:A`）** | 全 CPU 更新 UBO/SSBO/TLAS の `kFramesInFlight=2` 二重化＋静的 `postDescSets_[2]`＋全 2×2 静的計算セット＋永続履歴の非エイリアシング化。 | `VUID-vkUpdateDescriptorSets-None-03047`・`WRITE_AFTER_READ`・ドライバ未定義挙動／クラッシュを構造排除。 |
| **セーブ境界＆耐量子保護（`Q66:A`, `Q75:A`, `Q82:A`）** | Save Vault v3（Android 17 `ML-DSA-65`＋AES-256-GCM）＋`SaveSerializer` NaN/Inf・`±735m` 範囲外拒否。 | 改ざんセーブによる OOB/NaN 伝播・ロールバック攻撃を防御。 |
| **Android 17 マルチウィンドウ＆オーディオ耐障害性** | `<64px` 最小化スキップ・`OUT_OF_DATE` 上限・動的 `WindowInsets`・`density|fontScale`・有界 AAudio 再接続（上限 8 回）。 | 動的リサイズクラッシュ・カットアウト重なり・イヤホン抜去時の永久無音／スピンを防止。 |
| **Debug 限定計装・16KB ELF** | Validation / `VK_EXT_debug_utils` は Release 除外。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番負荷・シンボル露出を最小化。 |

---

## 4. 5 段階自動品質ゲート＋APA 実機検証ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 10 新規 4 スイート：Temporal 反射分散クリップ・3D Froxel 4 回転再投影・厳格 KTX2 マルチミップ改ざん拒否・深度/高架下雨遮蔽＆HLOD 地平線フェードを含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.10.0-phase10` Debug/Stripped Release APK・分離シンボル生成＋明示 `Validation+APA` ビルド検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

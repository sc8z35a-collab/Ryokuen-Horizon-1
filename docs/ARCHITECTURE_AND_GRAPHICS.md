# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 9）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.9.0-phase9`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・フレーム時間・APA トレース・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Vulkan Descriptor Set ＆ Sync Validation 仕様（`2026-12-01` 確認）**：`vkUpdateDescriptorSets(3)`（`VUID-vkUpdateDescriptorSets-None-03047`）および LunarG Synchronization Validation（`WRITE_AFTER_READ` ハザード）に準拠し、全 CPU 更新バッファ・TLAS・コンピュートディスクリプタセットを `kFramesInFlight = 2` へ完全分離、かつ `postDescSet_` のフレーム内更新を撤廃。
- **Android 17 GA（2026-06-16）＆ QPR 3 Beta 5（2026-12）**：App Bubbles / Bubble Bar / Desktop interactive PiP、`ML-DSA-65` PQC Keystore、`Safer Native DCL—C`、任意アスペクト比リサイズ・`WindowInsets`（`displayCutout | captionBar | systemGestures`）、`density|fontScale` 設定変更継続性、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`。
- **Android NDK AAudio 切断復旧仕様（`2026-11-26 UTC` 更新）**：データコールバック方式では `AAudioStreamBuilder_setErrorCallback()` の登録と、コールバック外スレッドでの `stop/close/reopen` が必須。
- **APK Signature Scheme v3.2（古典＋耐量子二重署名）**：Build-Tools 37+ 向け `scripts/sign_apk_v32_pqc.sh` により、ローカル Build-Tools 36.0.0 環境では `STANDBY`、Build-Tools 37+ 環境で自動有効化。
- **Android Vulkan Profile 2025（AVP 2025）＆ Qualcomm タイル拡張**：`VK_KHR_dynamic_rendering_local_read`、`VK_QCOM_tile_shading`（`2025-08-13` 仕様）、`VK_QCOM_tile_memory_heap`（`2025-05-05` 仕様）、`VkPhysicalDeviceVulkan12Features::drawIndirectCount` を起動時プローブで安全に検出・制御。

---

## 2. Phase 9 モジュラー Vulkan Render Graph & Zero-Sync-Hazard パイプライン

```mermaid
flowchart LR
    A["WorldStreamer (5 Districts / 2.25 km2)"] --> B["VulkanGeometryArena (9-Slot Device-Local + Ring DMA + 1-Draw HLOD)"]
    B --> C["Stage 1 (Double-Buffered): 16-Bone Skinning + 6-Plane & Prev-HiZ Occlusion Cull + Sky LUT"]
    C --> D["Stage 2-3: Global 4-CSM + Dyn C0-1 Shadows + DRS TBDR G-Buffer + Seamless CSM Blend Deferred"]
    D --> E["Stage 4: Persistent 5-Mip RG32F Hi-Z Pyramid + RG8 GTAO/ContactShadow + Spot-Cone Froxel Fog"]
    E --> F["Stage 5-6: DRS SSR/Double-Buffered RT -> 3x3 Denoise -> Unified SGSR 2.0 / Dual-Out TAAU"]
    F --> G["Stage 7-8: Unified Auto-Exposure + Bloom -> Static postDescSet_ (Context DoF + Rain Lens + AgX HDR10)"]
```

### 2.1 Zero-Sync-Hazard 完全ダブルバッファリング＆TAAU/SGSR 2.0 パリティ（`Q90:A`）
- `lightBuffers_[2]`・`computeParamsUbos_[2]`（`kComputeSlotStride = 512B`）・`cullClusterBuffers_[2]`・全コンピュートディスクリプタセット（`sgsr2Upscale`/`taau` は `frameSlot × pingPongB` の 4 セット完全分離）、および `VulkanRayQueryContext` の `tlas_[2]`・`tlasInstancesBufs_[2]`・`tlasScratchBufs_[2]`・`rtParamsUbos_[2]`・`descSets_[2]` をすべて `kFramesInFlight = 2` へ二重化し、`WRITE_AFTER_READ` データ競合を構造上排除。
- `shaders/taau_fallback.comp` へ `binding=5` (`uOutUpscaled`) を追加して `upscaledColor_` へ常時デュアル出力する設計へ統一。これにより `postDescSet_` は init/resize 時のみ更新（`renderFrame()` 内での `vkUpdateDescriptorSets` を全廃し `VUID-vkUpdateDescriptorSets-None-03047` を根絶）され、非 Adreno 端末でも Bloom・Closed-Loop GPU Auto-Exposure が完全稼働する。

### 2.2 永続 5-Mip RG32F Min/Max Hi-Z ピラミッド＆コンサバティブ GPU オクルージョンカリング（`Q91:A`）
- `hiZTex_` を `PhysicalAliasPool` から永続領域へ分離して `VK_FORMAT_R32G32_SFLOAT`（`.r`＝最近距離 `max`［SSR/RT/デノイザ互換］、`.g`＝最遠遮蔽深度 `min`［オクルージョンカリング用］）最大 5 ミップで構築し、フレーム末 Bloom による物理メモリ上書きを遮断。
- `shaders/gpu_cull.comp` が前フレーム `prevViewProj` による 8 頂点 AABB 投影・ミップ選択・DRS `prevDrsHalfUvBounds` クランプ後の 4 隅最小遮蔽深度比較を実行。初回／リサイズ直後・DRS 解像度変更・`>6m` テレポート・`>8.1°` 急旋回・カメラ近接／画面端クラスタは `shouldEnableHiZOcclusionCulling` およびシェーダ側フェイルオープンで安全にスキップし、ポップインを防止。

### 2.3 シームレス CSM 境界遷移・Reverse-Z コンタクトシャドウ・降雨レンズ／コンテキスト DoF（`Q92:A`, `Q93:A`）
- `shaders/deferred_lighting.frag` の 4-CSM サンプリングを各カスケード末尾 15% 帯域で隣接カスケードとエルミート補間するシームレス遷移へ強化。
- `gtaoTex_` を `VK_FORMAT_R8G8_UNORM` へ拡張し、`shaders/gtao_halfres.comp` 内で近距離（`0..22m`、`Nominal`/`Light` 熱ティア・昼間・CSM 有効時限定）6-tap Reverse-Z スクリーン空間コンタクトシャドウを統合（`.r`=GTAO, `.g`=ContactShadow）して縁石・タイヤ・歩行者足元の接地感を強化。
- `PostPushGpu` を Vulkan 保証最小サイズ **128B 厳密維持**のまま、`cameraForward.w` に降雨周縁レンズ水滴強度、`hdrOutputMode` 上位ビットに 16-bit 降雨位相をパックし、`Nominal` ティア限定でスキャナー起動／高速運転時の浅い DoF と画面外周限定の水滴屈折を `shaders/post_agx_hdr.frag` で適用。

---

## 3. セキュリティベースライン監査（Phase 9 強化済）

| セキュリティ軸 | Phase 9 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **統合アセット完全性（29 資産）** | 27 `.spv`＋`.glb`＋`.ktx2` を起動時定数時間 SHA-256 検証（フェイルクローズ）。 | APK 再梱包・個別バイナリ差し替え防止。 |
| **Vulkan 同期・メモリ安全性（`Q90:A`, `Q91:A`）** | 全 CPU 更新 UBO/SSBO/TLAS の `kFramesInFlight=2` 二重化＋静的 `postDescSet_`＋永続 Hi-Z 非エイリアシング化。 | `VUID-vkUpdateDescriptorSets-None-03047`・`WRITE_AFTER_READ`・ドライバ未定義挙動／クラッシュを構造排除。 |
| **セーブ境界＆耐量子保護（`Q66:A`, `Q75:A`, `Q82:A`）** | Save Vault v3（Android 17 `ML-DSA-65`＋AES-256-GCM）＋`SaveSerializer` NaN/Inf・`±735m` 範囲外拒否。 | 改ざんセーブによる OOB/NaN 伝播・ロールバック攻撃を防御。 |
| **Android 17 マルチウィンドウ＆オーディオ耐障害性** | `<64px` 最小化スキップ・`OUT_OF_DATE` 上限・動的 `WindowInsets`・`density|fontScale`・有界 AAudio 再接続（上限 8 回）。 | 動的リサイズクラッシュ・カットアウト重なり・イヤホン抜去時の永久無音／スピンを防止。 |
| **Debug 限定計装・16KB ELF** | Validation / `VK_EXT_debug_utils` は Release 除外。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番負荷・シンボル露出を最小化。 |

---

## 4. 5 段階自動品質ゲート＋APA 実機検証ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB/KTX2＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 9 新規 4 スイート：フレームスロット分離・Hi-Z 保守的遮蔽＆急旋回バイパス・CSM 15% 遷移連続性＆コンタクトシャドウ熱制御・コンテキスト DoF／降雨位相パックを含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.9.0-phase9` Debug/Stripped Release APK・分離シンボル生成＋明示 `Validation+APA` ビルド検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 11）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.11.0-phase11`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・フレーム時間・APA トレース・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Vulkan Features・Descriptor Set ＆ Sync Validation 仕様（`2026-12-02` 確認）**：`VkPhysicalDeviceFeatures::textureCompressionASTC_LDR`（`https://docs.vulkan.org/spec/latest/chapters/features.html`）、`vkUpdateDescriptorSets(3)`（`VUID-vkUpdateDescriptorSets-None-03047`）、LunarG Synchronization Validation（`WRITE_AFTER_READ` ハザード）に準拠し、全 CPU 更新バッファ・TLAS・コンピュートディスクリプタセットを `kFramesInFlight = 2` へ完全分離、かつ `postDescSets_[2]` を静的化。
- **GPU Pro 5 Hi-Z SSR ＆ SIGGRAPH 2015 Real-Time Rendering（`2026-12-02` 確認）**：Uludag 階層 Hi-Z スクリーンスペース反射（Reverse-Z 最近接 `.r` セルスキップ探索）および Frostbite 時間的再投影（Temporal Reprojection）ボリューメトリック／分散クリッピング反射デノイズをモバイル TBDR・Zero-Reallocation DRS 境界へ適応。
- **Android 17 GA（2026-06-16）＆ QPR 3 Beta 5（2026-12）**：App Bubbles / Bubble Bar / Desktop interactive PiP、`ML-DSA-65` PQC Keystore、`Safer Native DCL—C`、任意アスペクト比リサイズ・`WindowInsets`（`displayCutout | captionBar | systemGestures`）、`density|fontScale` 設定変更継続性、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`。
- **Android NDK AAudio 低遅延・切断復旧仕様（`2026-12-02` 確認）**：`AAUDIO_PERFORMANCE_MODE_LOW_LATENCY`、`AAUDIO_SHARING_MODE_EXCLUSIVE`（ALSA MMAP 迂回、失敗時は即 `SHARED` へフォールバック）、2×バースト・ダブルバッファ調整、`AAudioStreamBuilder_setErrorCallback()` 登録＋コールバック外スレッドでの `stop/close/reopen`。
- **APK Signature Scheme v3.2（古典＋耐量子二重署名）**：Build-Tools 37+ 向け `scripts/sign_apk_v32_pqc.sh` により、ローカル Build-Tools 36.0.0 環境では `STANDBY`、Build-Tools 37+ 環境で自動有効化。
- **Android Vulkan Profile 2025（AVP 2025）＆ Qualcomm タイル拡張**：`VK_KHR_dynamic_rendering_local_read`、`VK_QCOM_tile_shading`、`VK_QCOM_tile_memory_heap`、`VkPhysicalDeviceVulkan12Features::drawIndirectCount`、`VkPhysicalDeviceFeatures::textureCompressionASTC_LDR` を起動時プローブで安全に検出・制御。

---

## 2. Phase 11 モジュラー Vulkan Render Graph & Spatial Audio パイプライン

```mermaid
flowchart LR
    A["WorldStreamer (5 Districts / 2.25 km2) + Live GPU GLB/KTX2"] --> B["VulkanGeometryArena (9-Slot Device-Local + Ring DMA + Horizon-Faded HLOD)"]
    B --> C["Stage 1 (Double-Buffered): 16-Bone Skinning + 6-Plane & Prev-HiZ Occlusion Cull + Sky LUT"]
    C --> D["Stage 2-3: Global 4-CSM + GLB Beacon + DRS TBDR G-Buffer (ASTC 4x4) + Parallax Rain & Tire Spray"]
    D --> E["Stage 4: Persistent 5-Mip RG32F Hi-Z + RG8 GTAO/ContactShadow + Temporal 3D Froxel Fog A/B"]
    E --> F["Stage 5-6: 5-Mip Hi-Z SSR / Instance-Aware GGX+SkyVis RT -> Temporal 3x3 Variance-Clip Denoise A/B -> SGSR 2.0 / TAAU"]
    F --> G["Stage 7-8: Unified Auto-Exposure + Bloom -> Static postDescSets_[2] (Context DoF + Rain Lens + AgX HDR10)"]
```

### 2.1 階層 5-Mip Reverse-Z Hi-Z SSR ＋ 粗さ連動グロッシーコーンサンプリング（`Q102:A`, `Q105:A`）
- 追加 VRAM 0 B で、[`shaders/hiz_downsample.comp`](../shaders/hiz_downsample.comp) が生成する既存 5-mip RG32F Hi-Z ピラミッド（`.r`＝セル内最近接・最大 Reverse-Z）を [`shaders/ssr_stochastic.comp`](../shaders/ssr_stochastic.comp) から階層セルスキップ探索する。
- `cur.z > cellClosestZ` で空セル確定としてミップ上昇スキップし、`cur.z <= cellClosestZ` でミップ下降収束する。厳格ハードステップ上限 `kMaxHiZSteps = 32`・軸平行 `(±1,0)/(0,±1)` ゼロ除算ガード・DRS UV クランプにより GPU TDR とパディング滲みを構造防止し、ヒット距離と粗さに応じた 4 タップ回転グロッシーコーンサンプリングを行う。

### 2.2 TLAS `instanceCustomIndex` 材質別 GGX コーン Ray-Query 反射 ＋ 1-Ray 空可視性バウンス（`Q103:A`）
- BLAS 増設や頂点フェッチ SSBO 追加を行わず、[`vk_raytracing.cpp`](../app/src/main/cpp/graphics/vk_raytracing.cpp) が設定済みの `instanceCustomIndex`（`0`＝ヒーロー街区、`1`＝動的クリアコート車両、`2`＝歩行者、`16..24`＝5 地区アリーナセル）を [`shaders/rt_reflections_rq.comp`](../shaders/rt_reflections_rq.comp) 内で参照し、車両クリアコート塗装・歩行者シルエット・地区建築でヒットサーフェル材質を分岐評価する。
- 粗さ応答 GGX 半ベクトル摂動（`sampleGGXHalfVector`）を導入し、さらに `ThermalTier::Nominal` / `Light` 限定（`resAndFlags.z` bit 1）で 1 本の短距離上方向空可視性クエリ（`14.0m`, `gl_RayFlagsTerminateOnFirstHitEXT`）を追加して高架下・路地裏の暗部反射を物理整合させた。

### 2.3 ロックフリー多音源 NPC 交通ドップラー ＋ 湿潤路面タイヤ水膜/ドリフト合成 ＋ AAudio `EXCLUSIVE`→`SHARED` フォールバック（`Q104:A`, `Q105:A`）
- `static_assert(std::is_trivially_copyable_v<SpatialAudioParams>)` を強制したゼロアロケーション POD 構造体で最近接最大 4 台の走行 NPC 車両を受け取り、個別 ILD パン・逆二乗減衰・ドップラー通過音を合成する。
- `VehiclePhysics::cockpit()` の `speedKmh`・`lateralG`・`absOrDriftActive` と `rainWetness` から湿潤路面タイヤ水膜バンドパスノイズ＋ABS/ドリフトスキール音を合成し、4 タップ素数配置ステレオ初期反射ネットワークと全入力 `std::isfinite` サニタイズ＋`std::tanh` ソフトリミッタでクリッピングおよび NaN 伝播を排除した。
- Android 起動時は `AAUDIO_SHARING_MODE_EXCLUSIVE`＋2×バースト・ダブルバッファ調整を優先試行し、HAL 非対応・開始失敗時は即座に `AAUDIO_SHARING_MODE_SHARED` へフォールバックする。

### 2.4 Phase 10 基盤（Temporal 反射・Temporal Froxel・視差降雨・ASTC/GLB 実描画）
- `reflHistoryA_/B_` 3×3 分散クリッピング、永続 `160×90×32` `froxelFogA_/B_` 逆指数 Z 再投影＋静的 `postDescSets_[2]`、3 層深度/高架下遮蔽視差降雨＋車両テールライトタイヤスプレー、および SHA-256 検証済み 3-mip KTX2 ASTC 4×4（RGBA8 フォールバック付き）＆ GLB ビーコン実 GPU 描画をすべて維持する。

---

## 3. セキュリティベースライン監査（Phase 11 強化済）

| セキュリティ軸 | Phase 11 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **統合アセット完全性＆厳格パース（29 資産）** | 27 `.spv`＋`.glb` (`TG3_STRICT`)＋3-mip `.ktx2` (`parseKtx2ImageStrict`) を起動時定数時間 SHA-256 検証＋境界検証後に GPU 転送（フェイルクローズ）。 | APK 再梱包・改ざん KTX2 オフセット／整数オーバーフロー／重複スライスによるヒープ OOB を防止。 |
| **GPU TDR ＆ リアルタイムオーディオ安全性（`Q105:A`）** | Hi-Z SSR ハード上限 `kMaxHiZSteps = 32`＋軸ゼロ除算ガード＋DRS UV クランプ。`SpatialAudioParams` トリビアルコピー POD・ヒープ確保ゼロ・全浮動小数点 `isfinite` サニタイズ・`[-1, 1]` ハード保証。 | 軸平行レイ停滞による GPU TDR ハング、オーディオコールバック優先度逆転、NaN/Inf オーディオ爆音を構造防止。 |
| **Vulkan 同期・メモリ安全性（`Q90:A`, `Q100:A`）** | 全 CPU 更新 UBO/SSBO/TLAS の `kFramesInFlight=2` 二重化＋静的 `postDescSets_[2]`＋全 2×2 静的計算セット＋永続履歴の非エイリアシング化。 | `VUID-vkUpdateDescriptorSets-None-03047`・`WRITE_AFTER_READ`・ドライバ未定義挙動／クラッシュを構造排除。 |
| **セーブ境界＆耐量子保護（`Q66:A`, `Q75:A`, `Q82:A`）** | Save Vault v3（Android 17 `ML-DSA-65`＋AES-256-GCM）＋`SaveSerializer` NaN/Inf・`±735m` 範囲外拒否。 | 改ざんセーブによる OOB/NaN 伝播・ロールバック攻撃を防御。 |
| **Android 17 マルチウィンドウ＆オーディオ耐障害性** | `<64px` 最小化スキップ・`OUT_OF_DATE` 上限・動的 `WindowInsets`・`density|fontScale`・AAudio `EXCLUSIVE`→`SHARED` 自動フォールバック＋有界オフコールバック再接続（上限 8 回）。 | 動的リサイズクラッシュ・カットアウト重なり・HAL 非対応／イヤホン抜去時の無音／デッドロックを防止。 |
| **Debug 限定計装・16KB ELF** | Validation / `VK_EXT_debug_utils` は Release 除外。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番負荷・シンボル露出を最小化。 |

---

## 4. 5 段階自動品質ゲート＋APA 実機検証ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 11 新規 4 スイート：階層 5-Mip Reverse-Z Hi-Z SSR＆TDR ステップ上限・RT インスタンス材質/GGX/空可視性熱ゲート・ロックフリー多音源ドップラー＆湿潤タイヤ合成＆NaN 耐性・AAudio `EXCLUSIVE`→`SHARED` フォールバック＆ダブルバッファ計算を含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.11.0-phase11` Debug/Stripped Release APK・分離シンボル生成＋明示 `Validation+APA` ビルド検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

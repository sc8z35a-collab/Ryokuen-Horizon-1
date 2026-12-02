# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 8）

最終検証日：2026-12-01  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.8.0-phase8`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・フレーム時間・APA トレース・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Android 17 GA（2026-06-16）＆ QPR 3 Beta 5（2026-12）**：App Bubbles / Bubble Bar / Desktop interactive PiP、`ML-DSA-65` PQC Keystore、`Safer Native DCL—C`、任意アスペクト比リサイズ・`WindowInsets`（`displayCutout | captionBar | systemGestures`、`2026-12-01` 確認）、`density|fontScale` 設定変更継続性（`2026-09-29`/`2026-11-13` 確認）、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`。
- **Android NDK AAudio 切断復旧仕様（`2026-11-26 UTC` 更新）**：データコールバック方式では `AAudioStreamBuilder_setErrorCallback()` の登録と、コールバック外スレッドでの `stop/close/reopen` が必須（コールバック内クローズによるデッドロック回避）。
- **APK Signature Scheme v3.2（古典＋耐量子二重署名）**：Build-Tools 37+ 向け `scripts/sign_apk_v32_pqc.sh` により、ローカル Build-Tools 36.0.0 環境ではフェイルクローズ待機（`STANDBY`）、Build-Tools 37+ 環境では v3.2 二重署名へ自動切替。
- **Android Vulkan Profile 2025（AVP 2025）＆ Qualcomm タイル拡張**：`VK_KHR_dynamic_rendering_local_read`、`VK_QCOM_tile_shading`、`VK_QCOM_tile_memory_heap`（`2025-05-05` 仕様）、`VkPhysicalDeviceVulkan12Features::drawIndirectCount` を起動時プローブで安全に検出・制御。

---

## 2. Phase 8 モジュラー Vulkan Render Graph & Zero-Reallocation DRS パイプライン

```mermaid
flowchart LR
    A["WorldStreamer (5 Districts / 2.25 km2 / [-735,+735])"] --> B["VulkanGeometryArena (9-Slot Device-Local + Ring DMA + 1-Draw HLOD)"]
    B --> C["Pre-Geometry Compute: 2D 16-Bone Skinning + 6-Plane Reverse-Z GPU Cull + Sky LUT"]
    C --> D["Global 4-CSM + Dynamic Vehicles & 16-Bone Peds (C0-1) + DRS TBDR G-Buffer (renderW x renderH)"]
    D --> E["On-Chip Deferred (DRS renderArea): Unified Sky LUT IBL + 48B Directional Spot-Cone Lights"]
    E --> F["Aliased Pool @ DRS Half-Res: Hi-Z + GTAO + Spot-Cone Froxel God-Rays + SSR/RT -> 3x3 Denoise"]
    F --> G["SGSR 2.0 (Convert@DRS -> Upscale@Display) / TAAU -> GPU Auto-Exposure + Bloom -> AgX HDR10 PQ"]
```

### 2.1 Zero-Reallocation 動的解像度スケーリング（DRS × SGSR 2.0 / TAAU、`Q84:A`）
- `graphics/scene_lighting_culler.cpp` の `computeDrsViewport` が `effectiveDrsScale`（`1.0 -> 0.65`）を偶数整列された `renderWidth × renderHeight` および `halfRenderWidth × halfRenderHeight` へ量子化し、非にじみ上限 `uvMax = (renderDim - 0.5) / allocDim` を算出。
- `PhysicalAliasPool` 上の `VkImage` を一切再確保せず、Stage 3（`DynamicRenderingLocalRead` / TBDR `renderArea`・`Viewport`・`Scissor`）、Hi-Z、GTAO、SSR、Ray Query、3×3 Joint-Bilateral デノイザ、および SGSR 2.0 Convert を動的に縮小実行（0.65x 時にピクセル面積約 57.8% 削減）。SGSR 2.0 Upscale は整数クランプ `texelFetch` とサブレクト MDA UV クランプでネイティブ解像度へ再構成し、`post_agx_hdr.frag`（128B 厳密 push constant）で事前アップスケール・ポストアップスケール各ターゲットを正確に合成。

### 2.2 動的車両・16 ボーン歩行者 CSM シャドウキャスター＆48B 指向性スポットライト（`Q85:A`, `Q86:A`）
- 新規 `shaders/shadow_csm_dynamic.vert`（`ShadowDynamicPushGpu` 80B）を `csmRenderPass_` へ統合し、`shouldRenderDynamicShadowsForCascade` により Cascades 0–1（0〜45m、`Nominal`/`Light`/`Moderate` のみ有効・`Severe`/`Emergency` 自動スキップ）へ剛体車両および `pedSkinnedOutBuffer_` のライブスキニング歩行者の太陽光影を描画。
- `world::CityLightGpu` を 48 バイト（`spotDirCosAngle[4]`、`w <= -1.0` で従来点光源互換）へ拡張し、車両ヘッドライト（26° 前方下向きビーム）およびテールライト（55° 後方赤色コーン）を `deferred_lighting.frag`・`volumetric_fog.comp`・`rt_reflections_rq.comp` の 3 シェーダすべてで物理整合評価。

### 2.3 AAudio ホットプラグ自動復旧＆Android 17 安全インセット／`density` 耐性（`Q87:A`）
- `audio/spatial_audio_engine.cpp` に `AAudioStreamBuilder_setErrorCallback` と有界指数バックオフ状態機械 `AudioReconnectController`（最大 8 回リトライ・`0.25s..2.0s` クールダウン）を実装。エラーコールバック内ではアトミックフラグのみ立て、実際の停止・クローズ・再オープンをネイティブティック側の `pollRecovery(dt)` へ分離することで NDK デッドロックを防止。
- `MainActivity.java` に `WindowInsets.Type.displayCutout() | captionBar() | systemGestures()` リスナーと `onConfigurationChanged` インセット再適用を実装し、`AndroidManifest.xml` へ `density|fontScale` を追加してフォルダブル／外部ディスプレイ移動時の Vulkan 再生成を回避。

---

## 3. セキュリティベースライン監査（Phase 8 強化済）

| セキュリティ軸 | Phase 8 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **統合アセット完全性（29 資産）** | 27 `.spv`（`shadow_csm_dynamic.vert` 追加）＋`.glb`＋`.ktx2` を起動時定数時間 SHA-256 検証（フェイルクローズ）。 | APK 再梱包・個別バイナリ差し替え防止。 |
| **セーブ境界＆耐量子保護（`Q66:A`, `Q75:A`, `Q82:A`）** | Save Vault v3（Android 17 `ML-DSA-65`＋AES-256-GCM）＋`SaveSerializer` NaN/Inf・`±735m` 範囲外拒否。APK v3.2 スクリプト待機。 | 改ざんセーブによる OOB/NaN 伝播・ロールバック攻撃を防御。 |
| **Android 17 マルチウィンドウ＆オーディオ耐障害性（`Q82:A`, `Q87:A`）** | `<64px` 最小化スキップ・`OUT_OF_DATE` 上限（4 回）・動的 `WindowInsets`・`density|fontScale` 継続性・有界 AAudio 再接続（上限 8 回・デッドロックフリー）。 | 動的リサイズクラッシュ・カットアウト重なり・イヤホン抜去時の永久無音／再試行スピンを防止。 |
| **Debug 限定計装・16KB ELF** | Validation / `VK_EXT_debug_utils` は Release 除外。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番負荷・シンボル露出を最小化。 |

---

## 4. 5 段階自動品質ゲート＋APA 実機検証ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB/KTX2＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（DRS 偶数整列・非にじみ UV 上限・Cascade 0–1 動的影ポリシー・48B スポットコーン前後遮断・AAudio 切断→再接続＆上限 8 回打ち切り含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.8.0-phase8` Debug/Stripped Release APK・分離シンボル生成。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

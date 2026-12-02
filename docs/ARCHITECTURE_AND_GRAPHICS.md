# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 6）

最終検証日：2026-12-01  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.6.0-phase6`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・フレーム時間・APA トレース・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Android 17 PQC Keystore (`ML-DSA-65`)・挙動変更**（`https://developer.android.com/blog/posts/the-fourth-beta-of-android-17`, `https://developer.android.com/about/versions/17/behavior-changes-17` 2026-11-19 更新）：ハードウェア鍵による `ML-DSA-65` 署名、`Safer Native DCL—C`、`sw>=600dp` 任意アスペクト比リサイズ、`Background Audio Hardening`、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`。
- **APK Signature Scheme v3.2（古典＋耐量子二重署名）**（`https://source.android.com/docs/security/features/apksigning/v3-2` 2026-09-30 公開）：Block ID `0x70e1c89f` に古典＋PQC（`ML-DSA-65`/`ML-DSA-87`）署名者とストリッピング保護属性（`0xbf940529`/`0x9f06b79c`）を格納。ローカル Build-Tools 36.0.0 は v3.0 署名を維持し、`scripts/sign_apk_v32_pqc.sh` により Build-Tools 37+ 導入環境で即座に v3.2 二重署名へ切替可能。
- **Android Performance Analyzer (APA)**（`https://developer.android.com/android-performance-analyzer` 2026-11-23 更新、`https://developer.android.com/agi/sys-trace/system-profiler` 2026-11-06 更新）：Vulkan レンダーパスデバッグ名・GFXR・カスタム Perfetto 構成プロトコル（`scripts/apa_perfetto_poco_f7.pbtxt`）に対応。
- **Android Game State API・TBDR 拡張・AVP 2025**：`GameManager.setGameState()`、`VK_KHR_dynamic_rendering_local_read`、`VK_QCOM_tile_shading`、`VkPhysicalDeviceVulkan12Features::drawIndirectCount` を起動時プローブで安全に有効化。

---

## 2. Phase 6 モジュラー Vulkan Render Graph & エンドツーエンド GPU 駆動パイプライン

```mermaid
flowchart LR
    A["WorldStreamer (5 Districts / 2.25 km2 / SHA-256 Chunks)"] --> B["VulkanGeometryArena (9-Slot Device-Local + Ring DMA + 1-Draw HLOD)"]
    B --> C["Pre-Geometry Compute: 2D Batched 16-Bone Skinning + 6-Plane Reverse-Z GPU Cull + Sky LUT"]
    C --> D["4-Cascade CSM + G-Buffer (IndirectCount 9-Slot Arena + Skinned Pedestrians + Urban PBR)"]
    D --> E["On-Chip Deferred (LocalRead / TBDR Subpass): Unified Sky LUT IBL + Dynamic 32-Light Streamer"]
    E --> F["Aliased Shared Pool: Hi-Z + View-Space GTAO + SSR + Async 9-Slot Arena BLAS Surfel Ray Query"]
    F --> G["SGSR 2.0 / TAAU + Auto-Exposure + FP16-Guarded Kawase Bloom -> AgX HDR10 PQ + Horizon-Log Scanner"]
```

### 2.1 統一物理ライティング・GTAO 法線空間修正・32 灯動的ストリーミング（`Q71:A`, `Q72:A`）
- `shaders/gtao_halfres.comp` の `GtaoParams` UBO に `mat4 view` を追加し、G-Buffer ワールド法線を `normalize(mat3(uGtao.view) * worldNormal)` へ厳密変換してカメラ回転時の接触陰影歪みを解消。
- `shaders/deferred_lighting.frag`（`set = 0, binding = 5`）と `shaders/rt_reflections_rq.comp`（`binding = 6`）の両方で `skyLutTex_`（360°水平ラップ専用 `skyLutSampler_`）を参照し、空・IBL・大気フォグ・RT スカイミスの色と計算コストを統一。
- `graphics/scene_lighting_culler.hpp/.cpp` がプレイヤー／NPC 車両のヘッドライト（`-Z`）・テールライト（`+Z`）、アクティブ 3×3 セルの地区別街路灯・ネオン、および中央ランドマーク光源を視錐台可視性・距離・プレイヤー優先度で毎フレーム 32 スロットへ動的パックし、`uLights` へ供給。

### 2.2 エンドツーエンド GPU 駆動カリング＆ライブ 16 ボーン GPU スキニング群衆（`Q73:A`）
- `scene_lighting_culler.cpp` が Vulkan Reverse-Z `[0, 1]`（Pre-Rotation 0/90/180/270° 不変）の正確な 6 平面フラスタムを抽出して `gpu_cull.comp` へ供給し、`TRANSFER -> COMPUTE -> DRAW_INDIRECT` バリア付きで `vkCmdDrawIndexedIndirectCount`（非対応端末は `vkCmdDrawIndexed` へ自動フォールバック）により 9 スロットアリーナを 1 コール描画。
- `shaders/skinning.comp` を 2D バッチ実行（`vertexCount × pedCount`、ダブルバッファ `pedBoneBuffers_[0..1]`、`pedSkinnedOutBuffer_` 252 KB）へ拡張し、新規 `shaders/pedestrian_skinned.vert`（`set = 0, binding = 6` SSBO 参照）で最大 48 体の歩行者を個別の 16 ボーン歩行・雨傘アニメーション付きで 1 ドローコール描画（Emergency 熱ティア時は静的ポーズへ自動フォールバック）。

### 2.3 9 スロット非同期アリーナ BLAS＋RT ワールド空間サーフェル放射輝度（`Q74:A`）
- `vk_raytracing_plan.hpp`（`ArenaBlasBudgetPlanner`）および `vk_raytracing.cpp` が最大 9 スロット分のアリーナ BLAS ストレージ＋共有スクラッチを起動時に一括事前確保（16 MiB 上限・ゲームプレイ中 `vkAllocateMemory` 0 回）し、最寄り未構築セルを毎フレーム上限 1 セルで GPU インライン非同期構築して TLAS（最大 34 インスタンス）へ統合。
- `shaders/rt_reflections_rq.comp` はヒット点 `worldPos + R * hitT` にて `uSkyViewLut`・太陽光・動的 `uLights`・夜間建築窓発光を評価するワールド空間サーフェル放射輝度へ刷新。

---

## 3. セキュリティベースライン監査（Phase 6 強化済）

| セキュリティ軸 | Phase 6 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **統合アセット完全性（26 資産）** | 24 `.spv`（`pedestrian_skinned.vert` 追加）＋`.glb`＋`.ktx2` を起動時定数時間 SHA-256 検証（フェイルクローズ）。 | APK 再梱包・個別バイナリ差し替え防止。 |
| **Android 17 PQC セーブ保護＋APK v3.2 準備（`Q66:A`, `Q75:A`）** | Save Vault Envelope v3（Android 17 `ML-DSA-65`＋AES-256-GCM、Android 16 v2 自動フォールバック）に加え、Build-Tools 37+ 向け APK Signature Scheme v3.2 二重署名スクリプト `scripts/sign_apk_v32_pqc.sh` を CI 検証付で整備。 | 量子計算機耐性・セーブ改ざん/ロールバック防御・Android 17 GA 署名移行の即時化。 |
| **Android 17 事前準拠＆境界防御** | Safer Native DCL 静的検査、任意アスペクト比クランプ（`0.35..3.5`）、フォーカス限定 AAudio、GPU スキニング／ライト／BLAS メモリ上限クランプ。 | DCL 違反・シェーダ OOB 読込・`MemoryLimiter` 強制終了を防止。 |
| **Debug 限定計装・16KB ELF** | Validation / `VK_EXT_debug_utils` は Release 除外。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番負荷・シンボル露出を最小化。 |

---

## 4. 5 段階自動品質ゲート＋APA 実機検証ハーネス
1. **Gate 1**：全 24 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB/KTX2＋PAD `#tcf_astc`/ETC2＋統合 26 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（GTAO 法線回転不変性・Sky LUT UV 往復・Pre-Rotation Reverse-Z フラスタム＆アリーナ間接クラスタ・32 灯動的ストリーマー・9 スロット `ArenaBlasBudgetPlanner` 含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh` 環境プローブ＋`apa_perfetto_poco_f7.pbtxt` 構成検査＋`device_bench_poco_f7.sh` 構文検査。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.6.0-phase6` Debug/Stripped Release APK・分離シンボル生成。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。
6. **実機 APA ハーネス（`Q76:A`）**：実機 POCO F7 接続時に `./scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` で APA Perfetto トレース採取と予算合否判定（`VkValidation == 0`, `p95 <= 16.67ms`, `MemoryLimiter == 0`, `thermal <= 2`）を自動実行。

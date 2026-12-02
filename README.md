# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 6 Open-World Engine (`0.6.0-phase6`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v7）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 6 実装済みコア機能（`0.6.0-phase6`）
- **統一物理ライティング＆GTAO ビュー空間法線補正（`Q71:A`）**：`shaders/gtao_halfres.comp` にカメラ `mat4 view` を供給してワールド法線をビュー空間へ厳密変換し、カメラ回転時の遮蔽角歪みを解消。`shaders/deferred_lighting.frag` および `shaders/rt_reflections_rq.comp` の空・IBL・大気フォグ・RT スカイミスを `skyLutTex_`（192×108、`skyLutSampler_` 360°シームレスラップ）参照へ統一。
- **32 灯ダイナミック都市＆車両ライトストリーミング（`Q72:A`）**：`graphics/scene_lighting_culler.hpp/.cpp` がプレイヤー／NPC 車両のヘッドライト（`-Z`）・テールライト（`+Z`）、アクティブ 3×3 セルの地区別街路灯・ネオン光源、および中央ランドマーク光源を視錐台可視性・距離・プレイヤー優先度で毎フレーム 32 スロットへ動的パックし、`deferred_lighting.frag`・`volumetric_fog.comp`・`rt_reflections_rq.comp` へ同時供給。
- **エンドツーエンド GPU 駆動カリング＆ライブ 16 ボーン GPU スキニング群衆（`Q73:A`）**：正確な 6 平面 Reverse-Z VP フラスタム（Pre-Rotation 0/90/180/270° 不変）を `shaders/gpu_cull.comp` へ渡し、`vkCmdDrawIndexedIndirectCount`（非対応端末は直接 `vkCmdDrawIndexed` へ自動フォールバック）で 9 スロットアリーナを 1 コール描画。さらに `shaders/skinning.comp`（2D バッチ・ダブルバッファボーン）＋新規 `shaders/pedestrian_skinned.vert` で全歩行者（最大 48 体）を個別のライブ 16 ボーン歩行・雨傘展開アニメーションで 1 ドローコール描画。
- **9 スロット非同期アリーナ BLAS＋RT ヒット点ワールド放射輝度評価（`Q74:A`）**：`vk_raytracing_plan.hpp`（`ArenaBlasBudgetPlanner`）および `vk_raytracing.cpp` が最寄りアリーナセルをフレーム上限 1 セル・16 MiB ハード上限内で非同期 BLAS 構築して TLAS（最大 34 インスタンス）へ統合。`shaders/rt_reflections_rq.comp` のヒット時は `uSkyViewLut`・太陽光・動的 `uLights`・夜間建築窓発光を評価するワールド空間サーフェル放射輝度へ置換。
- **Android 17 APK Signature Scheme v3.2 移行準備＆APA Perfetto 計測強化（`Q75:A`, `Q76:A`）**：Build-Tools 37+ 環境で古典＋`ML-DSA-65` 二重署名を行う `scripts/sign_apk_v32_pqc.sh`、APA 向けカスタム Perfetto 設定 `scripts/apa_perfetto_poco_f7.pbtxt`、および `--perfetto` / `--enforce-budget` 合否判定付き `scripts/device_bench_poco_f7.sh` を統合。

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
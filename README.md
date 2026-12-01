# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 3 Render Graph Engine & Vertical Slice

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 宣言的 Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v4）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 3 実装済みコア機能（`0.3.0-phase3`）
- **宣言的 Vulkan Render Graph（DAG）＋自動バリア／一時メモリエイリアシング**：`graphics/render_graph.hpp/.cpp` が Kahn トポロジカルソート・循環依存フェイルクローズ検出・自動バリア／レイアウト遷移・非重複区間エイリアシングを実行し、`VulkanTbdrRenderer` が全 21 SPIR-V 1.6 シェーダー基盤を統合駆動。
- **フルオブジェクト Motion Vector（`R16G16_SFLOAT`）＋Qualcomm SGSR 2.0／TAAU 実稼働**：静的都市＋動的車両 9 台＋傘対応歩行者 36 名が `dynamic_entity.vert` 経由でオブジェクト単位の速度ベクトルを出力し、SGSR 2.0 2 パス（`sgsr2_convert` / `sgsr2_upscale`、BSD-3-Clause）または TAAU フォールバックを実フレームで実行。
- **ライブコンピュート＆ポストプロセス統合**：GPU 16 ボーン Compute スキニング（`skinning.comp`）、GPU カリング（`gpu_cull.comp`）、Sky-View LUT（`sky_lut.comp`）、4 段安定 CSM（`shadow_csm.vert`）、タイル完結 3D Interior Mapping（`gbuffer_city.frag`）、Reverse-Z Hi-Z（`hiz_downsample.comp`）、1/2 解像度 GTAO（`gtao_halfres.comp`）、3D フロストゥムボリュメトリックフォグ（`volumetric_fog.comp`）、GGX Stochastic SSR（`ssr_stochastic.comp`）、選択的 `VK_KHR_ray_query` 濡れ路面マイクロ反射（`rt_reflections_rq.comp`、ハードウェア検出時起動）、Dual-Kawase 3 パスブルーム（`bloom_kawase.comp`）、256-bin ヒストグラム自動露出（`auto_exposure_hist.comp`）、AgX＋CAS＋DoF＋HDR10 ST.2084 PQ 最終合成（`post_agx_hdr.frag`）。
- **自己修復型フレーム制御＆Android 17 異常検知連携**：`RenderGraphGovernor` が Vulkan GPU タイムスタンプ・ADPF 熱余裕度（10.5 秒周期＋Thermal-Adaptive Atmosphere）・Android 17 `ProfilingManager` `TRIGGER_TYPE_ANOMALY`（`AnomalyProfilerBridge.java`）を閉ループ統合し、スパイクやメモリ上限接近時に 1〜2 フレームでパス縮退・キャッシュ解放を実行。
- **ロックフリー音響連動ワールド同期（Audio-Reactive Coupling）**：`SpatialAudioEngine`（NDK `AAudio`、`onPause` 即停止）から降雨衝撃・低周波・エンジン倍音エネルギーをロックフリー原子値で GPU UBO へ還元し、水たまり波紋・雨粒ストリーク・ネオン微小フリッカーへ同期。
- **統合セキュリティ＆5 段階品質ゲート**：`INTERNET`・危険権限ゼロ（通常権限はハプティクス用 `VIBRATE` のみ）、全 21 SPIR-V＋GLB＋KTX2 資産の単一 SHA-256 マニフェスト（`assets/integrity.sha256`）起動時定数時間検証（フェイルクローズ）、Debug 専用 `VK_LAYER_KHRONOS_validation` 自動有効化、MIT `tinygltf` v3 厳格ローダー、StrongBox/TEE AES-256-GCM 原子 2 世代セーブ、16KB ELF / `GNU_RELRO` (`0x4000` + 専用 `LOAD` 分離) 検証、`llvm-strip` 済み Release APK＋分離シンボル。

## ビルド＆全 5 品質ゲート検証
```bash
./scripts/verify_all.sh
```
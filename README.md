# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 4 Open-World Engine (`0.4.0-phase4`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v5）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 4 実装済みコア機能（`0.4.0-phase4`）
- **共有 `VkDeviceMemory` 物理一時メモリエイリアシング＋35m 動的バブル BLAS/TLAS 実稼働**：`graphics/vk_memory_pool.hpp/.cpp` が 10 種の一時 Compute ターゲットを 64KB 境界の共有 `VkDeviceMemory` ヒープへ実バインドし、`graphics/vk_raytracing.hpp/.cpp` が静的都市 BLAS＋35m 半径動的バブル TLAS を構築して `rt_reflections_rq.comp` を実機ディスパッチ（非対応・高発熱時は Stochastic SSR へ無段階フォールバック）。レンダラー本体も `vulkan_renderer.cpp` / `vk_render_graph_passes.cpp` / `vk_memory_pool.cpp` / `vk_raytracing.cpp` へモジュラー分割。
- **モバイル GPU 最適化（Pre-Rotation・選択的 FP16・`ANativeWindow_setFrameRate`・ADPF `AWorkDuration`）**：OS の `currentTransform` に一致した Vulkan Pre-Rotation（SurfaceFlinger 回転パス排除）、深度・行列は FP32 維持＋カラー・AO・フォグ・ブルームの選択的 `mediump` FP16 化、FPS 変更時のみの `ANativeWindow_setFrameRate()` 呼び出し、`APerformanceHint_reportActualWorkDuration2()` による CPU/GPU 実測負荷通知を統合。
- **5 地区 2.25 km² セルストリーミング＋オクタヘドラル HLOD＋チャンク境界防御**：`world/world_streamer.hpp/.cpp` が 5 地区（都心／港湾／旧市街／高台住宅／工業地帯）の 5×5 グリッドを 3×3 アクティブセル（1 セル/フレーム上限）＋遠景 8 方向オクタヘドラル HLOD インポスターでストリーミング。各チャンクはマジック・頂点数/インデックス数上限・NaN 検査・FIPS 180-4 SHA-256 照合でフェイルクローズ検証。
- **5 幕ストーリー状態機械＆ダイエジェティック暗号スキャナ『Horizon-Log』**：`gameplay/mission_director.hpp/.cpp` が Act 1〜5 の進行とスキャン波動を管理し、既存 G-Buffer 深度・法線を再利用して `post_agx_hdr.frag` で追加パスゼロのバイザー走査演出を描画。
- **Save Schema v2 抗ロールバック暗号保管＋APA マーカー＋Play Asset Delivery `#tcf_astc`**：`KeystoreSaveVault.java`＋`save_format.hpp` が v1→v2 自動移行と単調増加世代カウンタ付き AAD 検証を実装。Debug/Profile 限定の `VK_EXT_debug_utils` ラベル（`vk_debug_markers.hpp`）を全 Render Graph パスへ付与し、AAB 向け `asset_packs/ryokuen_textures`（`#tcf_astc`＋ETC2 フォールバック）とオフライン Direct APK CI を並行維持。

## ビルド＆全 5 品質ゲート検証
```bash
./scripts/verify_all.sh
```
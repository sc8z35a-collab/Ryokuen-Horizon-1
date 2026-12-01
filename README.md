# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 5 Open-World Engine (`0.5.0-phase5`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v6）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 5 実装済みコア機能（`0.5.0-phase5`）
- **9 スロット GPU ジオメトリアリーナ＋1 ドローコール Octahedral HLOD スカイライン（`Q63:A`）**：`graphics/vk_geometry_arena.hpp/.cpp` が 3×3 ストリーミングセル用の固定長デバイスローカルアリーナと 2 重リングステージングバッファを起動時に一括確保（動的 `vkAllocateMemory` 0 回）。外周最大 16 セルは `shaders/hlod_impostor.vert/.frag` による 1 回のインスタンシング描画で 2.25 km² の遠景スカイラインを描画。
- **プロシージャル都市 PBR マイクロディテール＋FP16 オーバーフロー防御（`Q64:A`）**：`gbuffer_city.frag` に濡れ路面の雨滴波紋・水たまりクリアコート・車線/横断歩道・鋳鉄マンホール・地区別ネオンホログラフィック看板を追加し、`world_streamer.cpp` で地区別屋上シルエットを生成。全 `mediump` パスに HDR クランプを導入して FP16 `Inf`/`NaN` を防止。
- **`VK_KHR_dynamic_rendering_local_read` タイル高速パス＆AVP 2025 / `VK_QCOM_tile_shading` プローブ（`Q65:A`）**：対応 GPU ではオンチップタイルメモリの Dynamic Rendering Local Read パスを実行し、非対応端末は Vulkan 1.3 マルチサブパスへ自動フォールバック。
- **Android 17 ハードウェア耐量子署名（`ML-DSA-65`）二重セーブ保護＋Act 5 3 分岐結末（`Q66:A`, `Q68:A`）**：`KeystoreSaveVault.java` Envelope v3 が Android 17+ で `ML-DSA-65` 署名＋AES-256-GCM を適用（Android 16 は v2 自動フォールバック）。`MissionDirector` と `MainActivity` が Act 5 の 3 分岐結末（公開・取引・隠蔽）と Save Schema v3（v1/v2 自動移行＋改ざん復旧カウント）を統合。
- **Android 17 事前準拠・Game State API・POCO F7 実機検証ハーネス（`Q67:A`, `Q69:A`, `Q70:A`）**：`GameManager.setGameState()` をストリーミング負荷へ連動させ、Safer Native DCL 静的検査・任意アスペクト比リサイズ・Background Audio Hardening・`scripts/device_bench_poco_f7.sh` を統合。

## ビルド＆全 5 品質ゲート検証
```bash
./scripts/verify_all.sh
```

## 実機 POCO F7（Android 16〜17+）自動計測ハーネス
```bash
./scripts/device_bench_poco_f7.sh build/direct-apk/RyokuenHorizon-debug.apk
```
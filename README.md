# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 11 Open-World Engine (`0.11.0-phase11`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v12）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 11 実装済みコア機能（`0.11.0-phase11`）
- **階層 5-Mip Reverse-Z Hi-Z SSR ＋ 粗さ連動グロッシーコーンサンプリング（`Q102:A`, `Q105:A`）**：追加 VRAM 0 B で既存 5-mip RG32F Hi-Z ピラミッド（`.r`＝最近接最大 Reverse-Z）を階層セルスキップ探索（ハード上限 32 ステップによる GPU TDR 防止・軸平行ゼロ除算ガード・DRS UV クランプ）し、ヒット距離と粗さに応じた 4 タップ回転コーンサンプリングで濡れ路面・クリアコート反射を精緻化。
- **TLAS `instanceCustomIndex` 材質別 GGX コーン Ray-Query 反射 ＋ 熱制御 1-Ray 空可視性バウンス（`Q103:A`）**：BLAS 増設なしでヒーロー街区・5 地区アリーナ・動的クリアコート車両・歩行者のヒット材質を分岐評価し、粗さ応答 GGX コーン反射と `Nominal`/`Light` 熱ティア限定 1-Ray 上方向空可視性バウンス（高架下・路地裏の暗部再現）を追加。
- **ロックフリー多音源 NPC 交通ドップラー ＋ 湿潤路面タイヤ水膜/ドリフト合成 ＋ 4 タップ初期反射 ＋ AAudio `EXCLUSIVE`→`SHARED` フォールバック（`Q104:A`, `Q105:A`）**：`std::is_trivially_copyable_v<SpatialAudioParams>` 保証の固定長 POD 経由で最近接 4 台の走行車両ドップラー音、速度×降雨量連動タイヤハイドロプレーニング＋ABS/ドリフトスキール音、4 タップ素数配置ステレオ初期反射、および AAudio 低遅延 `EXCLUSIVE`（MMAP 2×バースト調整）試行→`SHARED` 自動フォールバックを実装。
- **Phase 1〜10 基盤継承**：Temporal Reflection Accumulation（3×3 分散クリップ）、Temporal 3D Froxel Volumetric Fog 再投影＋静的 `postDescSets_[2]`、3 層深度/高架下遮蔽視差降雨＋タイヤスプレー、SHA-256 検証済み 3-mip KTX2 ASTC 4×4 ＆ GLB 実 GPU 描画、Zero-Sync-Hazard `kFramesInFlight = 2`、Zero-Reallocation DRS (`1.0→0.65`)、Android 17 動的 `WindowInsets`・Save Vault v3（`ML-DSA-65`）、16KB ELF/`GNU_RELRO`、および 5 段階自動品質ゲート。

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
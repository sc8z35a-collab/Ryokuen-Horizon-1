# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 13 Open-World Engine (`0.13.0-phase13`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v14）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 13 実装済みコア機能（`0.13.0-phase13`）
- **空・路面・フォグ物理一貫化＆ゼロ UBO 拡張稲妻イラディアンス結合（`Q112:A`）**：`deferred_lighting.frag` から Phase 12 空 LUT を遮蔽していた旧正弦波雲レイヤを撤去し、`gbuffer_city.frag` に高速道路高架下（`abs(z + 55.0)`）のドライ路面シェルター減衰を導入。さらに既存未使用パディング（`FrameUniformBufferGpu::lightningFlashBits`／`FroxelUniformsGpu::shadowFlags[2]`）経由で UBO サイズ無増加のまま稲妻フラッシュを路面・ファサード・3D Froxel フォグ散乱へ同期結合（フラッシュ時は Froxel 即時ディスパッチ＋時間応答ブースト）。
- **ゼロアロケーション固定空間グリッド＆反応型交通・歩行者回避 AI（`Q113:A`）**：`crowd_traffic_ai.cpp` の毎フレーム `std::unordered_map` 再構築を固定長バケット配列（毎フレーム動的確保 0 回）へ置換。NPC 車両が同車線前方のプレイヤー／プレイヤー車両を検知した際に緊急制動＋クールダウン付きデュアルトーン（`410 Hz + 515 Hz`）クラクション音響を発火し、歩行者は接近する高速車両の前方危険領域を検知して歩道側へ緊急退避する。
- **Save Schema v4（FIPS 180-4 `Sha256` 内包＋コライダ安全車両ポーズ永続化）（`Q114:A`）**：`save_format.hpp` を 124B Schema v4 へ昇格し、内側検証を `fnv1a64` から既存の FIPS 180-4 `Sha256`（32B 定数時間照合）へ置換するとともに `vehicleX/Y/Z/Yaw`・`inVehicle` を境界検証付きで永続化（v1/v2/v3 自動移行対応）。復元・車両召喚時に `VehiclePhysics::resolveSafeSpawnPosition` で建物 AABB 干渉を排除し壁めり込みを防止。
- **単調 `"RGEN"` v1 `.gen` 昇格ロック＆レガシー 8 バイトダウングレード拒否（`Q115:A`）**：`KeystoreSaveVault.java` が初回レガシー 8B `.gen` 読込時に `.gen`（`"RYOKUEN_GEN_V1:"`）と `.gen.bak`（`"RYOKUEN_GEN_BAK_V1:"`）双方を 44B AES-256-GCM へ即時昇格し、昇格後の 8B 差し戻し・単体 `.gen` 削除・プライマリ→バックアップ AAD 流用・巻き戻しをすべてフェイルクローズ拒否（Gate 4 実 JVM でファイルシステム実動作を自動検証）。
- **Phase 1〜12 基盤継承**：動的 SSR ステップ `[4..32]`・ビット深度別 Triangular-PDF OLED ディザ・夜間月盤/星野/積乱雲＆遅延雷鳴（`d/343 m/s`）・車両衝突ハプティクス＆濡れ足音＆三角測量、階層 5-Mip Hi-Z SSR、GGX Ray-Query＋空可視性バウンス、NPC 4 台ドップラー＆AAudio `EXCLUSIVE`→`SHARED`、Zero-Sync-Hazard `kFramesInFlight = 2`、Zero-Reallocation DRS、Save Vault v3（`ML-DSA-65`）、16KB ELF/`GNU_RELRO`。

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
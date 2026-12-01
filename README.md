# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 1 Vertical Slice

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20 + Vulkan 1.3 TBDR 一人称オープンワールド 3D ゲームプロジェクト。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 TBDR グラフィック・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 1 実装済みコア機能
- **TBDR 2-Subpass Deferred PBR レンダラー**：`R8G8B8A8` + `A2B10G10R10` + `B10G11R11` + `D32_SFLOAT`（Reverse-Z）をオンチップタイルメモリ（`TRANSIENT` + `LAZILY_ALLOCATED` 優先、`BY_REGION` サブパス接続）で処理。
- **拡張 PBR・大気・HDR10**：マルチスキャタリング近似 GGX + クリアコート（車体/ガラス）+ Subsurface（植生）+ 動的雨天濡れアスファルト/水たまり波紋、物理 Rayleigh/Mie 大気散乱、32 動的都市ライト、ボリュメトリックフォグ、AgX トーンマッピング＋HDR10 ST.2084 PQ / sRGB 動的切替。
- **緑苑市垂直スライス生成**：黒潮ふ頭〜彩路クロス境界（約 320m × 320m）の幹線道路・二層高架・高層ガラスビル・ネオン繁華街・拠点ガレージ・コンテナ・停車車両・街路樹およびコリジョンを決定論的プロシージャル生成。
- **Android 16/17・セキュリティ・耐障害性**：`INTERNET` 権限ゼロのオフライン完結、単一固定エイリアス StrongBox/TEE AES-256-GCM 原子セーブ、ADPF Thermal API（10 秒間隔レート制限遵守＋ヒステリシス制御）、Android 17 メモリ制限対応ハードキャップ、16KB ページサイズ ELF/Zip アライメント。

## ビルド＆全 5 品質ゲート検証
```bash
./scripts/verify_all.sh
```
上記コマンドにより以下が一括検証される：
1. GLSL → SPIR-V 1.6（Vulkan 1.3）コンパイル＋`spirv-val` 厳格検証
2. ホスト C++20 ビルド＋AddressSanitizer / UndefinedBehaviorSanitizer 単体・境界値・セキュリティテスト
3. `clang-tidy --warnings-as-errors='*'` 静的解析
4. ゼロ Maven 依存・オフライン再現可能な Android APK ビルド（`scripts/build_apk_direct.sh`：Build-Tools 36.0.0 `aapt2`/`d8`/`zipalign -P 16`/`apksigner` v2+v3 + NDK r30 LTS `arm64-v8a` → `build/direct-apk/RyokuenHorizon-debug.apk`）
5. `llvm-readelf` による 16KB ELF `PT_LOAD` アライメント (`0x4000`) および `GNU_RELRO` 終端 16KB アライメント検証

Android Studio / Gradle からのビルドには `./gradlew :app:assembleDebug` も同梱している（AGP 8.13.2 / Gradle 8.13）。
# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 12 Open-World Engine (`0.12.0-phase12`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v13）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 12 実装済みコア機能（`0.12.0-phase12`）
- **動的 SSR ステップ予算・OLED Triangular-PDF ディザリング・実機ログ収集修正（`Q107:A`）**：`RenderGraphSchedule::ssrMaxSteps`（`[4..32]` クランプ）を `SsrUniformsGpu` 経由で `ssr_stochastic.comp` へ動的連携、`post_agx_hdr.frag` へ 8-bit sRGB（`±1/255`）／10-bit ST.2084 PQ（`±1/1023`）別 Triangular-PDF OLED ディザリングを追加、`device_bench_poco_f7.sh` に `RyokuenVkCtx`・`RyokuenBridge` ログ収集および `assetIntegrityErrors` 検査を統合。
- **夜間月盤・星野・荒天雲 Mie 散乱＆決定的雷閃光・遅延雷鳴（`d / 343 m/s`）（`Q108:A`）**：`sky_lut.comp` へ月盤・月暈・天頂星野・3 オクターブ荒天雲・既存未使用 `weatherParams.w` 閃光バーストを追加。`StormLightningScheduler` が `rainWetness >= 0.72` かつ非 `Severe` で発光（閃光時は奇数フレームでも Sky LUT 即時更新）、距離 `d / 343 m/s` 遅延でステレオ ILD パン付き雷鳴をロックフリー送信。
- **車両 AABB＋NPC 交通衝突テレメトリ・濡れ路面足音・ミッション三角測量（`Q109:A`）**：静的 AABB と NPC 交通車両の衝突速度（`lastImpactSpeedMs`）を 4-bit 量子化強度として Android 16 連続ハプティクス＆衝突音へ連動、歩行サイクル連動の左右交互濡れ路面足音スプラッシュ、`MissionDirector` の連続距離×方位三角測量信号（`SIG=XX%`）を実装。
- **AES-256-GCM 認証 `.gen` 単調カウンタ＆音響境界サニタイズ（`Q110:A`）**：`KeystoreSaveVault.java` の `.gen` カウンタを既存 AES-256-GCM マスター鍵＋スロット固有 AAD（`"RYOKUEN_GEN_V1:<slot>"`）による 44B `"RGEN"` v1 認証暗号へ昇格（旧 8B `.gen` からの自動移行付き・改ざん時フェイルクローズ、実 JVM 暗号自己検証を Gate 4 に統合）＋全新規音響インパルスの `isfinite`/範囲クランプを徹底。
- **Phase 1〜11 基盤継承**：階層 5-Mip Hi-Z SSR＋粗さコーン、TLAS `instanceCustomIndex` GGX Ray-Query＋1-Ray 空可視性バウンス、最近接 4 台 NPC ドップラー＋湿潤タイヤ水膜＋AAudio `EXCLUSIVE`→`SHARED` フォールバック、Temporal 反射・Temporal Froxel・視差降雨、実 GPU ASTC 4×4 / GLB ビーコン、Zero-Sync-Hazard `kFramesInFlight = 2`、Zero-Reallocation DRS (`1.0→0.65`)、Save Vault v3（`ML-DSA-65`）、16KB ELF/`GNU_RELRO`。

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
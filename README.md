# RYOKUEN HORIZON（緑苑ホライゾン）— Phase 14 Open-World Engine (`0.14.0-phase14`)

Android 16〜17+（基準端末：POCO F7 / Snapdragon 8s Gen 4 / Adreno 825 / HyperOS 3+）をターゲットとした、ネイティブ C++20/C11 + Vulkan 1.3 モジュラー Render Graph 搭載一人称オープンワールド 3D ゲームエンジン。

## ドキュメント
- ストーリー・5 地区都市構成・ルックデブ仕様：[docs/WORLD_AND_STORY_DESIGN.md](docs/WORLD_AND_STORY_DESIGN.md)
- システムアーキテクチャ・Vulkan 1.3 Render Graph・セキュリティ監査：[docs/ARCHITECTURE_AND_GRAPHICS.md](docs/ARCHITECTURE_AND_GRAPHICS.md)
- サプライチェーン構成（CycloneDX 1.5 SBOM v15）：[sbom/ryokuen-horizon.cdx.json](sbom/ryokuen-horizon.cdx.json)

## Phase 14 実装済みコア機能（`0.14.0-phase14`）
- **真のゼロアロケーション `noexcept` Top-32 動的ライト選別＆車両ブレーキ灯 2.4x フレア＋歩行者緊急退避ボーン連動（`Q117:A`）**：`scene_lighting_culler.cpp` から毎フレーム `std::vector` 確保を完全排除し固定スタック Top-32 挿入配列へ置換（OOM `std::terminate` リスク根絶）。`dynamic_entity.vert` で発光ランプへの車体塗装色乗算を除外し、プレイヤー／NPC 制動時にリアテールライトバー（`2.4x`）および動的赤色スポットコーン（`2.35x`・到達距離 `+4.5m`）を連動増光。歩行者 16 ボーン計算に緊急車両回避時の高速歩幅・前傾ポーズを接続。
- **単一スレッド FIFO 非同期セーブワーカー＆Android 17 QPR2 `ApplicationExitInfo` 起動時自己診断（`Q118:A`, `Q120:A`）**：`AsyncSaveDispatcher.java` で `onPause()`／Verdict 確定時の 3 回 `fsync()` を UI スレッドから完全分離（防御的クローン・FIFO 順序保証・`onDestroy()` 1500ms フラッシュ・失敗時 HUD `[SAVE:ERR]` 表示）。`AnomalyProfilerBridge.java` が起動時に `getHistoricalProcessExitReasons()` で直前の `REASON_LOW_MEMORY` / `REASON_MEMORY_LIMITER`（`"MemoryLimiter:AnonSwap"`）を検知し自動で省メモリ起動へ移行（`device_bench_poco_f7.sh` も `REASON_MEMORY_LIMITER` / `lowMemoryExits` 監視対応）。
- **Android 公式ゲームパッドトリガー／D-Pad＆Android 17 Desktop Windowing 外部キーボード統合入力（`Q119:A`）**：`DesktopGamepadInputMapper.java` でアナログトリガー（`AXIS_RTRIGGER`/`AXIS_GAS`・`AXIS_LTRIGGER`/`AXIS_BRAKE`・`KEYCODE_BUTTON_R2`/`L2`）・D-Pad Hat・外部キーボード（WASD/矢印＋機能キー、同時押し相殺、OS ショートカット非奪取）を統合し、`onWindowFocusChanged(false)` / `onPause()` 時の全入力ゼロクリアで暴走を防止。
- **Phase 1〜13 基盤継承**：空/路面/フォグ物理一貫化＆ゼロ UBO 稲妻イラディアンス、固定空間グリッド＆反応型交通クラクション/歩行者回避、Save Schema v4（FIPS 180-4 SHA-256＋コライダ安全車両復元）、単調 `"RGEN"` v1 `.gen` 昇格ロック、動的 SSR `[4..32]`、Triangular-PDF OLED ディザ、GGX Ray-Query、AAudio `EXCLUSIVE`→`SHARED`、Zero-Sync-Hazard `kFramesInFlight = 2`、Save Vault v3（`ML-DSA-65`）、16KB ELF/`GNU_RELRO`。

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
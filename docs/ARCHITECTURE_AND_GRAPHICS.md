# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 14）

最終検証日：2026-12-02  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.14.0-phase14`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh --perfetto --enforce-budget` と `scripts/apa_perfetto_poco_f7.pbtxt` により実機接続時の Validation・起動完全性ログ（`RyokuenVkCtx`）・フレーム時間・APA トレース・熱・`REASON_MEMORY_LIMITER` / `REASON_LOW_MEMORY` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Android Game Development — Monitor memory usage（2026-11-20 更新、`2026-12-02` 確認）**：`ActivityManager.getHistoricalProcessExitReasons()` による `REASON_LOW_MEMORY` および Android 17 QPR2（API 37.2）`REASON_MEMORY_LIMITER`（旧 Android 17 `"MemoryLimiter:AnonSwap"`）の起動時監査、および `onPause()` でのメインスレッド長時間ブロック（`oom_score_adj = 200` 滞留）回避。
- **Android Game Development — Handle controller actions（2026-11-23 更新）＆ Desktop Windowing（2026-11-13 更新、`2026-12-02` 確認）**：ショルダートリガー両方式（`AXIS_RTRIGGER`/`AXIS_GAS`・`AXIS_LTRIGGER`/`AXIS_BRAKE`＋`KEYCODE_BUTTON_R2`/`L2`）、D-Pad Hat、デスクトップウィンドウ環境向け外部キーボード操作とフォーカス喪失時リセット。
- **NIST FIPS 180-4 SHA-256 ＆ ITU-R BT.2100-3（`2026-12-02` 確認）**：Save Schema v4（124 B）内側定数時間 SHA-256 検証および 10-bit PQ / 8-bit sRGB Triangular-PDF OLED ディザリング。
- **Vulkan Features・Sync Validation・AAudio・APK Signature Scheme v3.2（`2026-12-02` 確認）**：`kFramesInFlight = 2` 完全分離、静的 `postDescSets_[2]`、`EXCLUSIVE`→`SHARED` フォールバック、Build-Tools 37+ 向け v3.2 PQC プローブ（36.0.0 環境では `STANDBY`）。

---

## 2. Phase 14 ゼロアロケーション照明・非同期永続化・統合入力・自己診断パイプライン

```mermaid
flowchart LR
    A["DesktopGamepadInputMapper + ApplicationExitInfo Startup Diagnosis"] --> B["WorldStreamer + Zero-Alloc Spatial Grid + Reactive AI & Panic Bones"]
    B --> C["Zero-Alloc noexcept Top-32 Light Culler (2.35x Brake Flare) + Un-Tinted Vehicle Lamps"]
    C --> D["Stage 1-4: Skinning + Prev-HiZ Cull + Sky LUT + 4-CSM + Underpass Dry Mask + Flash Froxel"]
    D --> E["Stage 5-8: DynSSR [4..32] / GGX RT -> Temporal Denoise -> SGSR2/TAAU -> AgX + TPDF Dither"]
    E --> F["AsyncSaveDispatcher (Single-Thread FIFO Worker) -> Save v4 SHA-256 -> KeystoreSaveVault RGEN Lock"]
```

### 2.1 真のゼロアロケーション `noexcept` Top-32 ライト選別＆車両ブレーキ灯・歩行者回避ボーン連動（`Q117:A`）
- [`buildDynamicUrbanLightList`](../app/src/main/cpp/graphics/scene_lighting_culler.cpp) から毎フレームの `std::vector<RankedLight>` ヒープ確保を排除し、固定スタック Top-32 挿入配列へ置換（`noexcept` 内 OOM `std::terminate` リスク根絶＆`<vector>` 依存除去）。
- [`shaders/dynamic_entity.vert`](../shaders/dynamic_entity.vert) で発光ランプ（`inMaterialParams.w > 1.0`）への車体塗装色乗算を除外し、プレイヤー／NPC 制動時（`inst.meta.y` ビット `2`）にリアテールライトバーを `2.4x` 増光＋動的赤色スポットを `2.35x`・到達距離 `+4.5 m` ブースト。[`DynamicEntitySceneSync::buildFrameData`](../app/src/main/cpp/world/dynamic_entities.cpp) で緊急回避中の歩行者へ高速歩幅・前傾回避ポーズを適用。

### 2.2 非同期 FIFO セーブワーカー＆Android 17 QPR2 `ApplicationExitInfo` 起動時自己診断（`Q118:A`, `Q120:A`）
- [`AsyncSaveDispatcher.java`](../app/src/main/java/com/ryokuen/horizon/security/AsyncSaveDispatcher.java) が `MainActivity.onPause()`／Verdict 確定時の暗号化＋3 回 `fsync()` を UI スレッドから単一 FIFO ワーカーへ分離（防御的クローン、`onDestroy()` 最大 `1500 ms` フラッシュ、書込失敗時は `[SAVE:ERR]` を HUD 表示）。
- [`AnomalyProfilerBridge.java`](../app/src/main/java/com/ryokuen/horizon/telemetry/AnomalyProfilerBridge.java) が起動時に `ActivityManager.getHistoricalProcessExitReasons()` で直前の `REASON_LOW_MEMORY` / `REASON_MEMORY_LIMITER`（`"MemoryLimiter:AnonSwap"`）を診断し、検知時は自動で `nativeOnMemoryAnomaly` 省メモリ起動＋HUD `[EXIT:MEMLIM]`/`[EXIT:LMK]` 表示を行う。[`scripts/device_bench_poco_f7.sh`](../scripts/device_bench_poco_f7.sh) も `REASON_MEMORY_LIMITER|MemoryLimiter` および `lowMemoryExits` を計測。

### 2.3 ゲームパッドアナログトリガー＆Android 17 Desktop Windowing 外部キーボード統合入力（`Q119:A`）
- [`DesktopGamepadInputMapper.java`](../app/src/main/java/com/ryokuen/horizon/input/DesktopGamepadInputMapper.java) がタッチ仮想スティック・ゲームパッド両スティック・アナログトリガー（`AXIS_RTRIGGER`/`AXIS_GAS`・`AXIS_LTRIGGER`/`AXIS_BRAKE`＋`KEYCODE_BUTTON_R2`/`L2`）・D-Pad Hat・外部キーボード（WASD/矢印、同時押し相殺、`Meta`/`Alt`/`Ctrl` ショートカット非奪取）を一元合成し、`onWindowFocusChanged(false)` / `onPause()` で全入力状態をゼロリセットする。

### 2.4 Phase 10〜13 基盤継承
- 空/路面/フォグ物理一貫化＆ゼロ UBO 稲妻イラディアンス、固定空間グリッド＆反応型交通クラクション/歩行者回避、Save Schema v4（FIPS 180-4 SHA-256＋コライダ安全車両復元）、単調 `"RGEN"` v1 `.gen` 昇格ロック、動的 SSR `[4..32]`、Triangular-PDF OLED ディザ、GGX Ray-Query、AAudio `EXCLUSIVE`→`SHARED` をすべて維持。

---

## 3. セキュリティ・耐障害性ベースライン監査（Phase 14 強化済）

| 監査軸 | Phase 14 実装 | 脅威・障害対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **非同期 FIFO セーブ整合＆単調 `"RGEN"` 昇格ロック（`Q115:A`, `Q118:A`, `Q120:A`）** | [`AsyncSaveDispatcher.java`](../app/src/main/java/com/ryokuen/horizon/security/AsyncSaveDispatcher.java) の単一スレッド直列実行＋防御的クローン＋[`KeystoreSaveVault.java`](../app/src/main/java/com/ryokuen/horizon/security/KeystoreSaveVault.java) の `.gen`/`.gen.bak` 昇格ロック＋Save Schema v4 内側 FIPS 180-4 SHA-256。 | UI スレッド `fsync` ANR、並行書込による `.gen` 順序逆転、移行後 8B ダウングレード、サイレント保存失敗を防止。 |
| **`noexcept` メモリ安全＆起動時 OOM 自己回復（`Q117:A`, `Q118:A`）** | [`buildDynamicUrbanLightList`](../app/src/main/cpp/graphics/scene_lighting_culler.cpp) および [`CrowdTrafficSimulation`](../app/src/main/cpp/world/crowd_traffic_ai.cpp) の毎フレーム動的確保 0 回＋`ApplicationExitInfo` 起動時省メモリ起動。 | `noexcept` 内 OOM `std::terminate` および Android 17 `MemoryLimiter` 反復キルループを防止。 |
| **入力境界防御（`Q119:A`）** | [`DesktopGamepadInputMapper.java`](../app/src/main/java/com/ryokuen/horizon/input/DesktopGamepadInputMapper.java) の `Float.isFinite` 軸クランプ・フォーカス喪失時フェイルセーフゼロリセット・OS システムショートカット非奪取。 | NaN 軸注入、デスクトップウィンドウ切替時の入力固着・暴走を防止。 |
| **統合アセット完全性＆16KB ELF** | 29 資産定数時間 SHA-256 起動検証＋16KB `PT_LOAD`/`GNU_RELRO` 整合＋`llvm-strip` 分離シンボル。 | APK 再梱包・不正 KTX2 OOB・本番シンボル露出を防止。 |

---

## 4. 5 段階自動品質ゲート＋実 Host JVM 総合検証＋APA 実機ハーネス
1. **Gate 1**：全 27 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB＋3-mip KTX2/ASTC＋PAD `#tcf_astc`/ETC2＋統合 29 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（Phase 14 新規 2 スイート：ゼロアロケーション固定 Top-32 ライト選別＆制動赤色スポット増光＆NaN 拒否、車両 `brakingActive`＆ブレーキ灯メタビット＆歩行者緊急退避前傾ボーン検証を含む）。
3. **Gate 3**：全 15 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`sign_apk_v32_pqc.sh`＋`apa_perfetto_poco_f7.pbtxt`＋`device_bench_poco_f7.sh` 検証。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.14.0-phase14` Debug/Stripped Release APK・分離シンボル生成＋**実 Host JVM 総合検証（`KeystoreSaveVault` RGEN 昇格ロック＋`AsyncSaveDispatcher` FIFO/クローン/失敗検知/フラッシュ＋`AnomalyProfilerBridge` `REASON_MEMORY_LIMITER`/`LOW_MEMORY` 分類＋`DesktopGamepadInputMapper` トリガー/WASD 相殺/NaN クランプ/フォーカス喪失リセット）**＋明示 `Validation+APA` ビルド検証。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。

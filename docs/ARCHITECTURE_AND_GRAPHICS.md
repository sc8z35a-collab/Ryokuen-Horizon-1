# 『RYOKUEN HORIZON』システムアーキテクチャ・グラフィック・セキュリティ設計書（Phase 5）

最終検証日：2026-12-01  
対象リポジトリ：`Ryokuen-Horizon-1`  
対象バージョン：`0.5.0-phase5`

---

## 1. 一次情報に基づくターゲットハードウェア・OS ベースライン

### 1.1 基準動作端末：POCO F7（`[確認済]`）
- **出典**：Xiaomi Global 公式スペック（`https://www.mi.com/global/product/poco-f7/specs/`、確認日 2026-12-01）、Qualcomm 公式 Snapdragon 8s Gen 4（`https://www.qualcomm.com/smartphones/products/8-series/snapdragon-8s-gen-4-mobile-platform`、確認日 2026-12-01）
- **SoC / CPU**：Snapdragon 8s Gen 4（TSMC 4nm、64-bit Kryo Octa-core、最大 3.21GHz）
- **GPU**：Qualcomm Adreno 825（Vulkan 1.3 / HW Ray Tracing w/ GI / SGSR 2.0 / 12GB LPDDR5X / UFS 4.1 / 2772×1280 120Hz HDR10+ AMOLED）
- **実機 GPU 実測値**：`[未確認/不明]`（VM 上に実機不在のため、`scripts/device_bench_poco_f7.sh` により実機接続時の Validation・フレーム時間 p50/p90/p95/p99・熱・`MemoryLimiter` を再現計測する）

### 1.2 対象 OS・SDK・Android/Vulkan 一次仕様（`[確認済]`）
- **Android 17 PQC Keystore (`ML-DSA-65`)・挙動変更**（`https://developer.android.com/blog/posts/the-fourth-beta-of-android-17`, `https://developer.android.com/about/versions/17/behavior-changes-17` 2026-11-19 更新）：ハードウェア鍵による `ML-DSA-65` 署名、`Safer Native DCL—C`（`System.load()` 禁止・静的 `System.loadLibrary()` のみ）、`sw>=600dp` 任意アスペクト比リサイズ強制、`Background Audio Hardening`、`TRIGGER_TYPE_ANOMALY` / `MemoryLimiter`。
- **Android Game State API**（`https://developer.android.com/games/optimize/adpf/gamemode/gamestate-api` 2026-11-24 UTC 更新）：`GameManager.setGameState()` によりセルロード中（`isLoading=true`）と通常探索（`MODE_GAMEPLAY_UNINTERRUPTIBLE`）を OS/HyperOS スケジューラへ通知。
- **TBDR タイルローカル拡張・AVP 2025**（`https://docs.vulkan.org/guide/latest/tile_based_rendering_best_practices.html`, `https://docs.vulkan.org/refpages/latest/refpages/source/VK_QCOM_tile_shading.html` 2025-08-13, `https://developer.android.com/ndk/guides/graphics/android-vulkan-profile` 2026-03-06）：`VK_KHR_dynamic_rendering_local_read` のオンチップタイルメモリ読み出し、Qualcomm `VK_QCOM_tile_shading` および AVP 2025 拡張の起動時プローブ。
- **Vulkan Pre-Rotation・`ANativeWindow_setFrameRate`・ADPF `AWorkDuration`・APA・PAD `#tcf_astc`**：Phase 4 一次仕様を引き継ぎ全パスへ統合。

---

## 2. Phase 5 モジュラー Vulkan Render Graph & 2.25 km² 実描画パイプライン

```mermaid
flowchart LR
    A["WorldStreamer (5 Districts / 2.25 km2 / SHA-256 Chunks + Rooftops)"] --> B["VulkanGeometryArena (9-Slot Device-Local Arena + Ring Staging DMA + 1-Draw HLOD Skyline)"]
    B --> C["Pre-Geometry Compute: 16-Bone Skinning + GPU Cull + Sky LUT"]
    C --> D["4-Cascade CSM (Hero + 3x3 Arena) + G-Buffer Urban PBR Micro-Detail"]
    D --> E["On-Chip Deferred: VK_KHR_dynamic_rendering_local_read OR Vulkan 1.3 TBDR Subpass"]
    E --> F["Aliased Shared VkDeviceMemory Pool: Hi-Z + GTAO + SSR + 35m Bubble BLAS/TLAS Ray Query"]
    F --> G["SGSR 2.0 / TAAU + Auto-Exposure + FP16-Guarded Kawase Bloom -> AgX HDR10 PQ + Horizon-Log Scanner"]
```

### 2.1 9 スロット GPU ジオメトリアリーナ＋1 ドローコール HLOD スカイライン（`Q63:A`）
- `graphics/vk_geometry_arena.hpp/.cpp` が 3×3 セル用の 9 スロット固定長デバイスローカル頂点/インデックスアリーナと 2 重リングステージングバッファを起動時に一括確保（ゲームプレイ中 `vkAllocateMemory` 0 回）。
- 外周最大 16 セルの遠景は `shaders/hlod_impostor.vert/.frag` を用いた 1 回のインスタンシングドローコール（`vkCmdDrawIndexed`）で 8 方向オクタヘドラル・スカイラインを G-Buffer へ直接描画する。

### 2.2 プロシージャル都市 PBR マイクロディテール＋FP16 オーバーフロー防御（`Q64:A`）
- `shaders/gbuffer_city.frag` に濡れ路面の雨滴波紋ノーマル・水たまりクリアコート・車線/横断歩道・鋳鉄マンホール・地区別ネオンホログラフィック看板を統合し、`world/world_streamer.cpp` で地区別屋上シルエット（HVAC・通信スパイア・港湾ガントリー・工業排気塔・旧市街ネオン庇）を生成。
- `gbuffer_city.frag` / `bloom_kawase.comp` / `post_agx_hdr.frag` で全 HDR 入力を `<= 4096.0` にクランプし、`mediump`（FP16）での `Inf`/`NaN` 伝播を防止。

### 2.3 `VK_KHR_dynamic_rendering_local_read` タイル高速パス＆Act 5 3 分岐結末（`Q65:A` / `Q68:A`）
- 対応 GPU では `vkCmdBeginRendering`＋`vkCmdSetRenderingAttachmentLocationsKHR`＋`vkCmdSetRenderingInputAttachmentIndicesKHR` により、G-Buffer と Deferred Lighting をオンチップタイルメモリ内で直結実行（非対応時は Vulkan 1.3 マルチサブパスへ自動フォールバック）。
- `gameplay/mission_director.hpp/.cpp` が Act 5 の 3 分岐結末（公開・取引・隠蔽）を管理し、全 6 中継ノード復号後に `MainActivity` の結末選択バーを表示、決定内容を Save Schema v3（80B）へ永続化する。

---

## 3. セキュリティベースライン監査（Phase 5 強化済）

| セキュリティ軸 | Phase 5 実装 | 脅威対策 |
|---|---|---|
| **最小権限・オフライン完結** | `INTERNET`・危険権限 0 件。通常権限 `android.permission.VIBRATE` のみ。 | ネットワーク攻撃面・PII 流出を排除。 |
| **統合アセット完全性（25 資産）** | 23 `.spv`（HLOD 2 本追加）＋`.glb`＋`.ktx2` を起動時定数時間 SHA-256 検証（フェイルクローズ）。 | APK 再梱包・個別バイナリ差し替え防止。 |
| **Android 17 PQC 二重セーブ保護（`Q66:A`）** | `KeystoreSaveVault` Envelope v3：Android 17+ 対応端末で `ML-DSA-65` ハードウェア署名検証後に AES-256-GCM 復号（Android 16 は v2 自動フォールバック、鍵総数 ≤ 2）。`SaveSerializer` v3 は v1/v2 自動前方移行＋抗ロールバック＋改ざん復旧カウント記録。 | 量子計算機耐性・暗号文改ざん・ロールバック攻撃を防御しつつ Keystore 鍵数上限を遵守。 |
| **Android 17 事前準拠（`Q67:A`）** | `verify_all.sh` による `System.load(`/DCL 禁止検査、任意アスペクト比クランプ（`0.35..3.5`）、フォーカス/レジューム限定 AAudio 制御。 | Safer Native DCL・大画面リサイズ・Background Audio 違反を防止。 |
| **Debug 限定計装・16KB ELF** | `VK_LAYER_KHRONOS_validation` / `VK_EXT_debug_utils` は Release から除去。16KB `PT_LOAD`・`GNU_RELRO` 整合・`llvm-strip`＋分離シンボル。 | 本番負荷・シンボル露出を最小化。 |

---

## 4. 5 段階自動品質ゲート＋実機検証ハーネス
1. **Gate 1**：全 23 GLSL シェーダーの Vulkan 1.3 / SPIR-V 1.6 検証＋GLB/KTX2＋PAD `#tcf_astc`/ETC2＋統合 25 資産 `integrity.sha256`。
2. **Gate 2**：Host Clang C++20/C11 ASan/UBSan テスト（9 スロット GPU アリーナ LRU・HLOD パック・Act 5 3 分岐・Save v1/v2→v3 移行＆抗ロールバック・`LocalRead`/`QCOM_tile_shading`/AVP2025 プローブ含む）。
3. **Gate 3**：全 14 本の C++ コアソースに対し `clang-tidy --warnings-as-errors='*'`（0 警告）＋Android 17 Safer Native DCL 静的検査＋`scripts/device_bench_poco_f7.sh` 構文検査。
4. **Gate 4**：NDK r30 LTS（`arm64-v8a`）＋Build-Tools 36.0.0（`javac --release 17 -Xlint:all -Werror`）で `0.5.0-phase5` Debug/Stripped Release APK・分離シンボル生成。
5. **Gate 5**：Debug/Stripped 両 `.so` の 16KB `PT_LOAD`・`GNU_RELRO` 整合・`GNU_STACK RW` 検証。
6. **実機ハーネス（`Q70:A`）**：実機 POCO F7 接続時に `./scripts/device_bench_poco_f7.sh` で Vulkan Validation 0 エラー・`gfxinfo` p50/p90/p95/p99・熱・`MemoryLimiter` を JSON 出力。

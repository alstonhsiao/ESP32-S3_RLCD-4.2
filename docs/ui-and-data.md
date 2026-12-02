# UI 與資料語義

本模組說明單色 RLCD 的設計意圖、aiusage 頁面資料語義、wireframe 與目前刷新策略。具體版面仍以 `../ui/aiusage-wireframe.html` 與韌體實作互相核對。

## UI 設計原則

- 場景是桌面／牆面 always-on 儀表，優先讓使用者快速掃到時間、溫度、狀態與重要數值。
- 只有黑白 1bpp；用大字、反白條、線框、留白與不同線型建立層次，不假設灰階或背光。
- 400×300 橫向畫布有限，一屏一事；細節由翻頁或 KEY 進入。
- 暗處不可讀是正常情境；文案與互動不能要求使用者在無環境光下確認細節。
- 新增 UI 先在 `../ui/` 建 wireframe 或 mock，再同步到 U8g2。

## aiusage 資料來源與語義

| 項目 | 內容 |
| --- | --- |
| API | `https://aiusage.apps.qianyinexus.com/data`；健康檢查為 `/health` |
| 來源 | `claude`、`codex:Alston`、`grok`、`codex:chihyi`、`agy:gemini`、`agy`、`ollama` |
| 週數值 | 週剩餘 % = `100 − used_weekly_pct` |
| 5h 數值 | 有滾動窗資料才顯示；沒有時顯示 `--` |
| 節奏標籤 | 七級動作標籤（2026-12-02 起與 usage-web、Telegram 對齊），見下方「週節奏判定」 |
| 上游 | 本機 ingest 處理敏感資料，裝置只接收衍生資料 |

### 週節奏判定（P1 與 P0、P2–P7 共用）

實作是 `firmware/aiusage_home/usage_forecast.h` 的 `calculatePace`／`sourcePace`，與 usage-web `analysis.js` 的 `calculatePace`（keyboardMaestro commit `4416260`）同一公式：

```
elapsedRatio = clamp((now − (resetAt − 7d)) / 7d, 0, 1)
ideal        = 100 × (1 − elapsedRatio)
gap          = clamp(remain, 0, 100) − ideal      // 正 = 用太慢
dailyBudget  = remain / ((resetAt − now) / 1d)    // 圖表頁 DAY
```

判斷順序：`NO DATA` → `RESET` → 七級。邊界值歸到靠近 ON PACE 的那一級（嚴格 `>`／`<`）。

| 條件 | status | 圖表頁全文 | P1 短碼 | 中文（Telegram） | 1bpp 強調 |
| --- | --- | --- | --- | --- | --- |
| gap > +20 | extreme-slow | `GO WAY FASTER` | `GO FAST+++` | 大幅多用 | 反白框 |
| +10 < gap ≤ +20 | very-slow | `GO MUCH FASTER` | `GO FAST++` | 明顯多用 | — |
| +3 < gap ≤ +10 | slow | `GO FASTER` | `GO FAST+` | 可以多用 | — |
| −3 ≤ gap ≤ +3 | ok | `ON PACE` | `ON PACE` | 進度合理 | — |
| −10 ≤ gap < −3 | fast | `GO SLOWER` | `GO SLOW-` | 稍微放慢 | — |
| −20 ≤ gap < −10 | very-fast | `GO MUCH SLOWER` | `GO SLOW--` | 明顯放慢 | — |
| gap < −20 | extreme-fast | `GO WAY SLOWER` | `GO SLOW---` | 大幅放慢 | 反白框 |
| resetAt ≤ now | reset | `RESET` | `RESET` | — | 不顯示 DAY |
| 週缺、5H 有 | no-week | `NO WEEK` | `NO WEEK` | 週額度暫缺 | — |
| 週或 resetAt 缺值、無時鐘 | unavailable | `NO DATA` | `NO DATA` | — | — |

短碼的 `+` 表示「該多用」、`-` 表示「該少用」，個數代表級數。P1 PACE 欄只有約 78 px，所以用短碼（helvB08，最寬 `GO FAST+++`／`GO SLOW---` 65 px，反白框 71 px，置中於 x=352）；圖表頁右上角寬度足夠，顯示全文（最長 14 字元，6x13 字型約 84 px）。RLCD 沒有中文字型，中文只出現在文件與 Telegram。

Contabo 的 `/data` 公開可用；`/trigger` 需要 Basic Auth，韌體刻意不帶帳密，預期回 401 並只記錄 Serial，不影響正常輪詢。空資料時保留 trigger／重試路徑，但目前無法主動補資料，須等 Mac 排程同步。

不要把彩色 Web UI 原樣搬到 RLCD。資料若繼續膨脹，優先讓 API 只回最新資料與有限歷史點，並保留離線／stale 狀態。

## 頁面路由

| 頁面 | 目的 | 主要輸入／輸出 | 注意事項 |
| --- | --- | --- | --- |
| P1 QUOTA OVERVIEW | 七列依序顯示 Claude、Alston、Grok、Chihyi、AGY GEM、AGY C/G、Ollama | 每列顯示週與 5H 的剩餘百分比、各自的重設倒數及週消耗節奏 PACE（七級短碼） | 週與 5H 分別以 100 減已用百分比。缺少來源、失敗或缺少對應欄位時數值顯示 `--`，PACE 顯示 `NO DATA`／`NO WEEK` |
| P8 Trend | 看近期週剩餘趨勢 | 有限歷史點、七種 1bpp 線型（Gemini 為空心圓實線，AGY C/G 為細點線）、輔助線 | 多線重疊時優先可讀性，並以 P0、P2–P7 單源頁補足 |
| P0、P2–P7 Source Trend | 分別看 Claude／Alston／Grok／Chihyi／AGY GEM／AGY C/G／Ollama 最近 10 天週剩餘 | 單一來源剩餘曲線、reset、due/reset 理想線、斜率摘要 | 實際資料限制最近 10 天；提前 reset 時理想線在事件點截斷，reset 後重新由 100% 開始；右上角節奏為七級全文（與 P1 同一 gap 判定）；`S`／`T` 實測與理想斜率只作參考數字，不再產生判定，reset 後不足 6 小時 `S` 顯示 `--`。詳情頁列出每日建議額度（DAY，RESET 時 `--`）與本週預測 |
| Error／Partial | 讓失敗狀態仍可讀 | 無資料、部分來源、重試與連線狀態 | 不得以白屏掩蓋 HTTP、Wi-Fi 或資料問題 |

## Wireframe 與參考實作

- 人類預覽入口：`../ui/README.md`；HTML wireframe：`../ui/aiusage-wireframe.html`。該 wireframe 已對齊九頁頁序，並保留 Error／Partial 狀態供失敗路徑驗收。
- `../ui/` 的版面應與 `../firmware/aiusage_home/aiusage_home.ino` 的 `PAGE_VIEW`／`DISPLAY_ORDER` 與 P0–P8 對照，不要只改其中一邊。
- ClaudeSlate 是同一塊硬體的參考專案，可借鏡 400×300 單色資訊設計、進度條、折線、BOOT 翻頁、captive portal、離線狀態與軟體反顯；需求不符時以本 repo 規則為準。

## 刷新與功耗邊界

- 目前實作採長間隔拉資料、分鐘級時鐘刷新與較慢的自動翻頁；精確週期以主 sketch 常數為準。
- 互動時可即時更新，但靜態畫面不應無意義全屏重繪。
- Wi-Fi 連線、HTTPS、語音與高 FPS 動畫都要在設計或回報中標示為高耗電模式。

## ALL DETAIL 預測（2026-10-16）

預測以最新成功快照的 `ts_epoch` 為基準，假設七天週期與後續維持本週累積平均消耗：`d = (reset − observed) / 86400`、`e = 7 − d`、`v = (100 − R) / e`、`P = R − v × d`。`R` 為週剩餘百分比。`P < 0` 時顯示 `EARLY x.xD`，提前天數為 `d − R / v`；否則顯示 `LEFT xx%`。零消耗可預測剩 100%，避免除零；額度用完直接顯示 `USED UP`。

週期未滿 12 小時先顯示 `WARMUP`；資料超過 6 小時、未來快照、缺失時間、已過期 reset 或失敗來源不顯示數字預測。分鐘重畫不會讓同一筆資料的預測餘額自行改善。

USD 為未使用額度的訂閱費分攤估值，並非退款或可兌現餘額。為與網站一致，採「月費 ÷ 4 × 顯示的整數預測剩餘比例」。預設月費 CLAUDE 20、CHIHYI 21、ALSTON 21、GROK 30、OLLAMA 20、AGY 20（Google AI Pro US$19.99 取整）USD，集中於韌體常數；實際訂閱不同時應調整。

顯示維持 `U8G2_R1`、400×300、1bpp，需要環境光。新增預測只做本機計算；每 15 分鐘抓資料、分鐘級重畫、每 5 分鐘翻頁與互動延遲更新策略維持原設定，沒有新增 Wi-Fi 連線或刷新。

## ALL DETAIL D 五欄儀表（2026-10-16）

使用者選定 `ui/all-detail-layout-options.html` 的 D 方案。P0 採五個等距 76px 欄位（CLAUDE／CHIHYI／ALSTON／GROK／OLLAMA），以垂直分隔線區分來源；從上到下為名稱、週剩餘大字與 bar、分行節奏、預測、5H／D／W。`LEFT xx%` 與 USD 分開兩行，`EARLY` 與提前天數分開兩行；失敗來源保留名稱，數值顯示 `--`，預測區呈現 MISSING／SRC FAIL。D 最大值的 `*` 仍保留，連線來源名稱省略。標頭顯示本地時間，UPD 提示出現時預留空間；底欄維持既有狀態與電量。

畫布維持 R1 400×300、1bpp、無背光；內容止於 y=252，底欄分隔線 y=258。實際 U8g2 字型輸出存於 `ui/all-detail-d.svg` 與 `ui/all-detail-d-partial.svg`，供現行 wireframe 載入；固定快照只用於預覽。此次只調整顯示，預測公式、GPIO、15 分鐘抓取、分鐘刷新、5 分鐘翻頁與 Wi-Fi 關閉策略均不變。

## AGY 來源與 ALL DETAIL 六欄（2026-11-26）

上游 `/data` 新增 `agy` 來源（origin `cloudcode-pa-v1internal`，plan `Google AI Pro`），欄位與其他來源相同：`used_weekly_pct`、`used_5h_pct`、`resets_weekly_at`，另帶 Gemini 子配額 `gemini_used_pct`／`gemini_resets_at`。韌體只讀共通欄位，週剩餘 = `100 − used_weekly_pct`；Gemini 子配額目前不上屏（一屏一事），之後若需要再放進 AGY 詳情頁。

韌體 `N_SOURCES` 5→6、`PAGE_COUNT` 7→8。P0 由五個 76px 欄改為六個 64px 欄（x = 10 + i×64），週剩餘大字由 helvB18 改 helvB14、欄名由 helvB10 改 helvB08（OLLAMA／ALSTON 原本離分隔線僅 1px），bar 與分隔線寬 54px，其餘 y 座標不變。P1 圖例改 6x10 單行，AGY 使用新增的 style 5 細點線。P7 為 AGY 單源趨勢圖。顯示仍為 `U8G2_R1` 400×300、1bpp、無背光；抓取 15 分鐘、分鐘重畫、5 分鐘翻頁與 Wi-Fi 關閉策略不變，翻完一輪由 35 分鐘變 40 分鐘。

`ui/aiusage-wireframe.html` 與 `ui/all-detail-d*.svg` 已與韌體同步：六欄（2026-11-26）、新頁序與 ALL DETAIL 欄序 Claude／Alston／Chihyi／Grok／Ollama／AGY（2026-11-27）。原 NEED_REVIEW 已歸檔，見 `archive/need-review-archive.md`。

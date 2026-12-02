# aiusage_home — P0–P8

從 `https://aiusage.apps.qianyinexus.com/data` 拉 JSON，在 RLCD 畫 **週剩餘 %**（`100 − used_weekly_pct`）。

Contabo 的 `/data` 公開可用；`/trigger` 需要 Basic Auth，韌體刻意不帶帳密，預期回 401 並只記錄 Serial，不影響正常輪詢。空資料時保留 trigger／重試路徑，但目前無法主動補資料，須等 Mac 排程同步。

200 且解析成功（有 points）後，把 ETag 原樣留在 RAM（不寫 flash），下次輪詢送 `If-None-Match`；開機或快照無效時不送。資料未變而回 304 時視為成功：不解析、不覆寫畫面、不顯示 `UPD` 或錯誤，底欄維持 Online／idle。其他錯誤碼仍顯示 HTTP err 並保留 ETag；0 points 的 trigger／重試路徑不變。

## 換頁（BOOT 鍵）

| 操作 | 功能 |
| --- | --- |
| **短按 BOOT** | P0 Claude → P1 QUOTA OVERVIEW → P2 Alston → P3 Grok → P4 Chihyi → P5 AGY GEM → P6 AGY C/G → P7 Ollama → P8 Trend；停止操作約 5 秒後在**背景**拉取新資料（期間右上角 `SYNC`，完成後 `UPD` 1 秒）；輪詢中按鍵照樣即時換頁 |
| **長按 BOOT 約 3 秒** | 進入 WiFi 配網（AP `AIUsage-RLCD`）；若背景輪詢進行中則自動排隊，輪詢結束後才開 portal |
| **短按 KEY**（GPIO18） | 直接跳到 `P0`（Claude 10 天圖）；同樣重設自動翻頁計時，5 秒無操作後背景拉取 |
| PWR | 只負責開關機（硬體電源 IC，未接 GPIO），韌體讀不到 |

BOOT 是板上靠近 USB 的 **BOOT** 側鍵（GPIO0），不是 PWR。

## 頁面

| 頁 | 內容 |
| --- | --- |
| **P1 QUOTA OVERVIEW** | 七列依序顯示 Claude、Alston、Grok、Chihyi、AGY GEM、AGY C/G、Ollama。每列顯示週與 5H 的剩餘百分比、各自的重設倒數及週消耗節奏 PACE。缺值顯示 `--` |
| **P8 Trend** | 最近 10 天、最多 720 點（20 分鐘一格，較密雲端點自動降取樣）剩餘折線（七源線型不同）+ 100/7 輔助虛線 |
| **P0、P2–P7 Source Trend** | P0 Claude、P2 Alston、P3 Grok、P4 Chihyi、P5 AGY GEM、P6 AGY C/G、P7 Ollama 各自一頁。最近 10 天剩餘曲線、實際時間軸、reset 標記、due/reset 理想斜率；提前 reset 時截斷理想線。詳情頁列出每日建議額度與本週預測 |

## 功能

| 項目 | 說明 |
| --- | --- |
| 版面 | 現行 P0–P8 以主 sketch 為準；`ui/aiusage-wireframe.html` 已同步頁面路由與 Error／Partial 狀態 |
| 來源 | `claude`、`codex:Alston`、`grok`、`codex:chihyi`、`agy:gemini`、`agy`、`ollama` |
| 刷新 | 資料 **15 分鐘**、自動翻頁 **5 分鐘**（P0–P8 一輪約 45 分鐘）、reset 倒數／電量在**分鐘變時重畫**；P0、P2–P7 只使用最新 10 天歷史點 |
| Wi‑Fi | **間歇**：只在拉 `/data`（或配網）時連線，結束後 `WIFI_OFF`；底欄 `live`=連線中、`idle`=有資料但 radio 關 |
| 手動更新 | 短按換頁後若 5 秒內沒有再按，背景拉取一次新資料並短暫顯示 `UPD`；連續翻頁只在最後一次按鍵後觸發一次。**所有輪詢（開機首拉、15 分鐘排程、手動延遲拉取）都在背景 FreeRTOS task 執行，BOOT 按鍵全程 50ms 輪詢不間斷** |
| P1 語意 | % 皆為剩餘；無 5h 窗顯示 `--`；節奏以週剩餘與七天理想剩餘的 gap 判定，七級短碼 `GO FAST+++`／`GO FAST++`／`GO FAST+`／`ON PACE`／`GO SLOW-`／`GO SLOW--`／`GO SLOW---`，兩個極端級反白；對照表見 `docs/ui-and-data.md`「週節奏判定」 |
| P0、P2–P7 語意 | Y 軸為剩餘 %；理想線由每個 reset 到該週期 due/reset 計算；提前 reset 不強制拉到 0%；reset 後資料不足 6 小時／3 點時實測斜率顯示 `--`。右上角節奏與 P1 同一 gap 判定，顯示七級全文（`GO WAY FASTER`…`GO WAY SLOWER`），兩個極端級反白；`S`／`T` 斜率只作參考。10 天視窗以 20 分鐘網格降取樣（最多 720 點），確保較早的 reset 也在窗內、理想線可從真實 reset 錨點滿高畫出 |
| 時鐘 | NTP（UTC+8） |
| 電量 | GPIO4 ADC（有 18650 才顯示） |
| WiFi | `secrets.h` 優先；否則 **WiFiManager**（會記住上次配網） |

## 首次配網

螢幕顯示 **WIFI SETUP / AP: AIUsage-RLCD** 時：

1. 手機連 WiFi：`AIUsage-RLCD`（僅 2.4 GHz 可給 ESP 用）
2. 開啟 `http://192.168.4.1`
3. 選家中 2.4G WiFi、輸入密碼、儲存
4. 板子連上後會自動拉 `/data` 並畫 P0

或編輯 `secrets.h`（由 `secrets.h.example` 複製）後重燒：

```cpp
#define WIFI_SSID "你的SSID"
#define WIFI_PASS "你的密碼"
```

`secrets.h` 已在 `.gitignore`，勿提交。

## 編譯燒錄

從 repo 根目錄使用鎖定腳本；它會編譯、尋找 USB 埠、燒錄並檢查 Serial：

```bash
.agents/skills/flash-firmware/scripts/flash.sh
```

Agent 執行前須先讀 [`flash-firmware` skill](../../.agents/skills/flash-firmware/SKILL.md)。板級設定、依賴與人類手動 `arduino-cli` 備援見 [`docs/firmware-operations.md`](../../docs/firmware-operations.md)。

## 預期 Serial

```text
aiusage_home: boot
WiFi OK 192.168.x.x
poll ok: pts=96 C=56 H=88 A=22 G=42 O=70
```

## 預期畫面

- 七列依序顯示 Claude、Alston、Grok、Chihyi、AGY GEM、AGY C/G、Ollama。標頭顯示 QUOTA OVERVIEW 與時間。
- P8 顯示七條趨勢線，AGY GEM 使用空心圓實線，AGY C/G 使用細點線。
- 底欄顯示連線狀態、ingest 時間與電量

## ALL DETAIL 預測

每欄中段分兩行顯示 `EARLY`／`3.4D`（預計提前 3.4 天用完）或 `LEFT 40%`／`~$2.00`（重置時預計剩 40%，約值 USD 2.00）。依最新快照的本週累積平均消耗推估，並非最近幾小時的即時速度；`D` 仍是接下來的每日平均預算；`*` 標示日預算最高的來源。連線來源名稱（origin）不佔用欄位。

週期未滿 12 小時顯示 `WARMUP`；資料超過 6 小時或無效時暫停預測；`USED UP` 表示額度已用完。USD 採月費除以 4 的四週制，僅為未使用價值估算，並非退款；預設月費 Claude 20、Chihyi 21、Alston 21、Grok 30、Ollama 20 USD，可於韌體集中常數調整。

畫布維持 `U8G2_R1`、400×300、1bpp，沒有背光。新增計算不改變資料拉取、Wi-Fi 連線與刷新頻率。公式及邊界說明見 [`docs/ui-and-data.md`](../../docs/ui-and-data.md#all-detail-預測2026-10-16)。

## 預測公式驗證（不操作裝置）

在 repo 根目錄執行：

```bash
c++ -std=c++11 -Wall -Wextra -Werror firmware/aiusage_home/test/test_usage_forecast.cpp -o /tmp/rlcd-test-forecast
/tmp/rlcd-test-forecast
```

涵蓋七級 gap 嚴格邊界（含任務規格的 14 組驗收輸入，執行時會印出）、剛好用完、提前用完、零消耗、快照時間固定、重置、偏舊與無效資料。成功拉取資料時 Serial 另輸出各來源的 `P0 ... ideal=... gap=... pace=<status> (<label>) forecast=... observed=...` 供實機與網頁核對。

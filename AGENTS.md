# WUWAOS 開發指引

適用於整個 repository。WUWAOS 是以 C11 和 RISC-V 組合語言實作的教學作業系統，目標平台為 QEMU virt、RV64、128 MiB RAM。網站是搭配核心原始碼的教材。以下核心、測試與 Git 規則適用全案，網站設計規則只適用於 `docs/`。

## 工作前先定位範圍

- 先檢查 `git status -sb`、最近的提交及相關程式碼。從 `README.md` 找啟動方式，從 `docs/CODE_GUIDE.md` 找模組入口，從 `planning/plan_current.md` 找驗收缺口。歷史 Spec 保留當時的設計，現況以目前程式碼和可重現測試為準。
- 本次明確授權的範圍可直接執行，包含必要的測試、機械性修改與相依呼叫點。若有未決的技術或設計取捨，先列出具體選項、影響與推薦方案，取得明確答覆後再實作。範圍擴大、新依賴、刪除既有功能、改動 ABI 或磁碟格式都屬於重要取捨。未回覆不表示同意。
- 只在 `main` 工作。保留既有未提交修改，不擅自建立 branch、PR 或 worktree，不 force push。commit、push 與網站部署依當次授權分開處理。推送前核對遠端進度及 `git diff --check`。
- 若任務是教學，先用一個具體情境說明硬體或 OS 行為，讓學習者推演狀態變化。要求先學後寫時，等確認理解再實作，接著逐段對照原始碼與測試。直接交付實作的任務照指定範圍執行。

## 模組責任與相容性

| 位置 | 修改前應確認的邊界 |
| --- | --- |
| `bootloader/`、`arch/riscv/` | Flash 載入器獨立連結。核心入口、trap frame、context 和 linker script 的位置、對齊與容量限制須一致。 |
| `kernel/boot/`、`drivers/` | 啟動時以 `fdt_open` 建立索引。VirtIO MMIO 探測和佇列位址寫入共用 `drivers/virtio/mmio.*`，各驅動自行協商功能、管理 DMA 與復原。 |
| `kernel/proc/`、`kernel/ipc/` | PCB 持有共用資源，TCB 持有執行與等待狀態。各 hart 有獨立 current 與 scheduler stack。就緒佇列共用，執行時由核心全域鎖保護。追蹤入列、取消、喚醒、退出與回收順序。 |
| `kernel/mm/` | 變更映射時核對 PTE、頁框引用與 pin、COW、swap 失敗回復和跨 hart TLB 失效。 |
| `kernel/fs/`、`kernel/io/` | 保留 WUFS 版本相容性、journal 提交順序、目錄與 inode 一致性。核對 FD/OFD 引用、pipe 兩端關閉、TTY session 與錯誤傳遞。 |
| `include/`、`kernel/syscall/`、`kernel/exec/`、`user/` | 由 syscall 編號一路核對核心分派、使用者包裝與 shell。保留 ELF 配置、回傳值、使用者映像大小及既有 CLI。 |
| `ui/`、`docs/` | 前者是核心內桌面，後者是 VitePress 教材。核心透過 TTY 和事件介面連接桌面。網站工作不連帶修改核心。 |

優先消除重複的規則與狀態管理。抽取共用函式前先核對錯誤碼、資源所有權、鎖定範圍、可否阻塞及失敗清理。避免為了縮短程式碼改變執行順序。保留組合語言入口、回呼、測試探針和單獨連結的工具所需符號。

## 建置與驗證

在專案根目錄執行與修改相關的檢查。Windows 可經 WSL Ubuntu 執行。主機測試可指定 `HOST_CC=gcc`，交叉編譯使用 Clang、LLD 和 LLVM 工具。

| 變更 | 驗證方式 |
| --- | --- |
| 核心、驅動、使用者程式或 Makefile | `make -j4 all build/kernel-disk.elf build/boot-flash.img`。確認增量建置、映像名稱、連結順序與大小限制。 |
| TCB、排程、同步、裝置探索、WUFS | `make test-host` 執行四組原生測試。`test-kmutex` 只驗證獨立原型，執行期的 FS 和 VM 使用 KernelGate。 |
| 開機、執行緒、TTY、桌面 | `python3 -B tools/test_thread_stage_a.py`。涉及 GPU／輸入時加 `--gui`。 |
| CLI、WUFS、pipe、多 hart | `python3 -B tools/test_kernel_cli.py`。共用 QEMU、序列埠和 QMP 操作放在 `tools/qemu_guest.py`。 |
| VM、COW、swap | `make test-cow`。需要 QEMU 和 llvm-nm。 |
| 核心鎖效能 | `python3 -B tools/benchmark_bkl.py --harts 1 2 3 4`。記錄環境、迭代次數、吞吐量、競爭比例和等待時間。 |
| 教材與網站 | `npm ci` 後執行 `npm run docs:build`。互動改動另檢查實際操作。 |

- 使用獨立測試映像。不要對使用中的磁碟執行主機寫入，不要遞迴刪除 `build/`。保留既有磁碟、swap、日誌和 portable 環境。
- 分開報告建置、主機測試、QEMU、瀏覽器與部署結果。未執行標示 `NOT_RUN`，失敗記錄重現方法和原因。不要把歷史紀錄或教學動畫當成本次實測。
- 變更模組責任或可見行為時同步更新現行文件與來源連結。保留歷史驗收紀錄。

## 網站設計前的確認

- 版面、配色、字型、插圖、動畫或導覽有新設計時，先提供可檢視的草圖、截圖或實際參考連結。多種方向可行時列出 2–3 個選項及優缺點。取得選擇後才動手，避免擅自替換架構圖或教材內容。
- 保留 VitePress、Vue、SVG、導覽與原始碼連結。優先共用既有元件和 `usePlayback`。視覺調整後檢查桌機和窄螢幕的字級、圖解、溢出、鍵盤操作及減少動態效果設定。

## 網站設計方向

- **預設使用淺色／白色視覺風格**：清楚的背景、柔和的色塊、足夠留白及一致的文字顏色。可以保留現有主題機制，不要為了改版增加不必要的深色模式工作。
- **可讀性優先，盡量避免小字**：正文與教學解說以 **16–18px** 為基準，行高約 **1.6–1.8**；重要標籤、圖例、側欄、按鈕與輔助資訊以 **14–16px** 為基準。承載必要資訊的可見文字原則上**不得低於 14px**。標題依層級明顯放大。
- **SVG 圖中的字也算文字**：檢查實際顯示後的尺寸，不能只看 SVG 內標記的 `font-size`。圖縮小後若看不清楚，應增加圖的空間、簡化標籤、分層或允許局部放大／捲動，**不可把文字再縮小來硬塞**。
- 使用清楚的字型層級、對齊、間距與內容分組。中英文、RISC-V 暫存器名、程式名稱與程式碼應易讀；避免整頁都是極小的英文大寫 eyebrow、metadata 或難辨認的淡色文字。
- 優先使用**圖示／小型 SVG 插畫＋清楚標籤**呈現 CPU、RAM、Device、Process、Kernel 等元件。圖示是輔助辨識，不能取代必要文字；以整體架構關係為主角，不要堆滿外觀相同的矩形卡片。
- **禁止裝飾性單邊彩色邊框**：不要替卡片、說明框或面板加粗的 `border-left`、`border-top`、單側色帶或用偽元素做同樣效果。需要強調時改用柔和的整塊背景色、語意標籤、圖示與文字層級。
- 色塊須協調、對比足夠；限制不必要的光暈、漸層、粒子與花俏動畫。保持專業的 Developer Documentation／Technical Textbook 氣質。

## 教材圖解與動畫

- 採取 **一張清楚的固定架構圖＋目前節點／箭頭高亮＋一小段同步解說**。先讓靜態圖容易理解，再加入動態效果。
- Process State、Context Switch、Scheduling、Sv39 Page Table Walk 等概念優先用 SVG 元件呈現；需要時依前面章節的學習順序逐步補充，不必一次改完整站。
- 節點位置盡可能保持穩定；只動畫正在發生的狀態轉移／資料流。必要時使用上一個／下一個／播放／暫停／重設，**不要主動加入複雜參數表單、故障注入或 Dashboard**。
- 解說文字集中、簡短，技術欄位、概念說明與 Source Code Reference 清楚區分。不要把一個簡單觀念拆成許多擁擠的小卡片。
- 架構圖與流程須依 WUWAOS **目前真實原始碼**及 `docs/CODE_GUIDE.md`、`docs/visual-system.md` 等文件核對；區分實作、規劃、教學示意與實際 QEMU Trace，不得直接套用其他 OS 的未實作機制。

## Skills：網站工作前先閱讀

網站新增、重設計或大幅修改 UI 時，**先實際閱讀並使用** Repository 已有的適用 Skills（包含必要 references），不要只口頭列出名稱：

- `.agents/skills/frontend-design/SKILL.md` — 視覺方向、排版與資訊層級
- `.agents/skills/web-design-guidelines/SKILL.md` — UI／UX 審查
- `.agents/skills/accessibility/SKILL.md` — 文字可讀性、鍵盤操作與清楚的焦點
- `.agents/skills/wuwaos-interactive-labs/SKILL.md` — 修改四個互動教學頁面時使用

若 `.agents/skills/motion-prompt/SKILL.md` 已存在，也可閱讀並依實際需求選用少量動效；**檔案不存在時不必為了遵守此規則自行安裝**。Claude Code 若未自動辨識 `.agents/skills/`，直接讀取對應 `SKILL.md`。

## 進階 UI 視覺與流暢度（務必同時重視）

- **先有吸引人的外觀，再安排互動**：每次網頁改版都要先確定整體構圖、排版、留白、字級、圖示、色塊與資訊層級；避免只加動畫、懸浮效果就宣稱設計完成。選擇 2–3 個成熟網站，從不同站點各借鏡一項特點，不要照抄某個產品的版型或品牌。
- 動態操作要自然：Hover／Click／Focus 的回饋、所選節點與解說切換、可中斷的動畫都應清楚平穩。動畫應有目的、節奏一致、不改變圖中固定節點位置，也不造成版面跳動。
- **網站 UI 工作額外先讀** `.agents/skills/wuwaos-visual-interaction/SKILL.md`、`references/site-patterns.md` 與 `references/design-review.md`，在設計與互動之間作完整取捨。必要時參考其署名的 UI/UX Pro Max 規則。
- 遇到使用者反映「卡頓／不絲滑」時，先判斷是視覺轉場不自然，還是有實際效能問題。前者先改善動效設計；後者參考 `.agents/skills/performance/SKILL.md`，並以實際瀏覽器證據診斷，不可憑感覺宣稱性能提升。
- 當次任務未明確要求安裝新套件時，優先使用既有 Vue／CSS／SVG；`motion-v`、其他重型框架或套件只能在具體需求成立後再考慮。

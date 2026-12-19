# 目前進度

## 核心路線圖

核心與使用者程式繼續由主機交叉編譯。各項實作與驗收範圍見 [xv6-riscv 核心對照](./plan.md#核心路線圖2026-11-15)。

- **程式執行**：`exec_argv`、CLI `run <path> [args]` 與 512 KiB 的靜態 ELF 載入區已實作。QEMU Flash CLI 通過參數、跨頁 BSS、失敗後保留原行程與 fork 繼承驗證。
- **行程生命週期**：`wait(-1, &status)` 與 CLI `wait [pid]` 已實作。`kill` 沿用直接子行程限制及 PID 1 保護，孤兒由 scheduler 回收。QEMU 直接開機、Flash 磁碟開機及既有 Thread Stage A 回歸通過。
- **Copy-on-Write**：Fork 共享常駐頁框，使用者 Store Fault 與 Kernel Copyout 共用寫入處理。FIFO 整組換出共享頁框，保留獨立 Swap 槽位。測試與效能比較見 [Spec 35](../docs/SPEC-35-copy-on-write.md)。
- **FD**：`fstat` 和唯讀目錄 FD 已通過基本 QEMU Flash CLI 驗收。
- **WUFS**：WUFS0003 另存升級、hard link、unlink 後保留 FD、最後關閉回收、跨操作 cache 和有界 FD 寫入批次提交已通過 CLI 驗收。已驗證重啟持久性與 redo 重播。
- **驅動介面**：WUFS0003 console 裝置節點與 PLIC UART RX 中斷已通過 CLI 驗收。
- **排程與 SMP（零 BKL）**：已徹底移除全域 Big Kernel Lock（`8cea5e3`–`cafd361`），改由共用 `SpinLock`、底層／裝置鎖、`proc_lock` 跨 `context_switch` 交接、TTY／IO／FS 細粒度鎖，以及兩層 per-`VmSpace` 快路徑與精準遠端 TLB 失效保護。QEMU 1–4 Hart 直接與 Flash CLI、COW 2／3 Hart、Thread Stage A 及主機 50,000 次排程壓測全部通過；4 Hart `fault` 吞吐量較 BKL 版本提升 18.6x（3.40x 多 Hart 加速），`pipe` 提升 7.5x。詳見 [Spec 36](../docs/SPEC-36-smp-bkl.md)。GUI 和長時間壓測仍為 `NOT_RUN`。

## 既有實作與驗收

- 多執行緒 B／C 已補代表性 QEMU 驗收，含同一行程時間片搶占、阻塞 join、pipe 恢復與回收。Windows CLI 已驗證用主機工具更新原磁碟的核心並從備份回復。見 [驗收紀錄](./plan.md#多執行緒與核心更新驗收)。
- Windows 預編譯 CLI 已完成打包與原生 QEMU 開機驗收。Windows 使用者安裝 QEMU、解壓 [CLI v1](https://github.com/johnson931128/WUWAOS/releases/tag/cli-windows-v1) 後可在 CMD 輸入 `WUWAOS`，重啟可讀回已寫入的檔案。
- 網站總覽與〈開始使用〉已發布至 GitHub Pages（`55585cc`）。公開頁通過桌機、320px 窄螢幕與鍵盤導覽檢查，本機通過 Chrome 200% 縮放檢查。詳見 [本輪網站改版](./plan.md#網站總覽與開始使用2026-11-11)。
- Thread 階段 A 保留既有基本回歸；目前 B（共享位址／stack、create／join／exit）與 C（FD pin、cwd snapshot、group exit、child wait claim、fork／exec 排他）皆已實作。2026-11-12 補齊建立取消錯誤傳遞、退出 scope 防護、channel 等待取消結果與退出期間的新 wait／join 拒絕，移除過時階段 A 註解。詳見 [B/C 紀錄](../docs/thread-stage-b.md) 與 [Spec 34](../docs/SPEC-34-threads.md)。本輪缺少 Clang／Make／可用 WSL 或 portable 工具鏈，編譯 NOT_RUN；QEMU／CLI runtime 當時 NOT_RUN，不沿用先前編譯結果宣稱本次通過。D（demo／專用清單）未實作。
- CLI 磁碟開機已驗收。PowerShell 在專案根目錄執行 `wsl -d Ubuntu -- make run-disk`，由 OpenSBI 與 flash 載入器從一顆 WUFS 磁碟啟動至 `wuwaos/>`。已驗證新磁碟、重啟後讀回檔案及缺少磁碟時停止開機。詳見 [CLI 磁碟開機](./plan.md#cli-磁碟開機2026-11-09)。
- CLI 文件已同步並通過 VitePress 建置。來源 `8b8ce26` 已推送至 `main`，`gh-pages` `4725bb6` 部署成功，已核對公開首頁、入門、開機、歷程與 journal 復原頁的更新內容。 [部署紀錄](https://github.com/johnson931128/WUWAOS/actions/runs/42569717948)
- 整體進度：第 1 階段、2A、2B1 保留既有驗收；2026-11-08 的 2B2、2C 與第 3–6 階段已實作、整合編譯成功。2B2、2C 已補驗收；第 3–6 階段的執行驗收仍為 NOT_RUN。
- 第 1 階段：多 TTY/session 已完成並有既有 QEMU/GDB 驗收；後續四視窗見第 5 階段。
- 第 2 階段：2026-11-14 完成 2B2、2C QEMU 驗收。Block event wait、WUFS pipeline、Swap 換入／換出與單次 EIO 還原 PTE 通過；GPU 正常 present 完成 22 組 transfer／flush。確認範圍見 [2B2、2C 執行驗收](./plan.md#_2b2、2c-執行驗收2026-11-14)。
- 第 3 階段：已實作 Block 安全 reset／offline 與 GPU 有界復原／降級；故障路徑 NOT_RUN。
- 第 4 階段：已實作 process/scheduler 真實 guard page，生命週期靜態 review；尚無 emergency trap stack，runtime NOT_RUN。
- 第 5 階段：已實作四視窗、焦點／z-order／拖曳／viewport resize／session close；VT 仍固定 100×30，GUI NOT_RUN。
- 第 6 階段：已實作 fs_replace／Fan 安全替換、ERR_UNCERTAIN 與 UART 統一診斷；儲存／故障／重播 NOT_RUN。
- 已完成：Spec 33 原始碼分層。
- 2026-11-12 Thread 網站 A：Spec 34、ThreadFlow 的 RR／I/O／join 共 16 步，以及 threads／processes／scheduling／CODE_GUIDE／導覽均已更新。來源 a7a5ab0 已推送 main，最終 build 成功；gh-pages ab00261，Pages 工作 43168921351 completed/success，公開 Thread 頁與 Spec 34 HTTP 200 並含新版內容。Chrome 1440 light/dark、390 light/dark、320 light 的互動／axe／溢出／至少 14px 圖中文字檢查通過。D 介面 NOT_IMPLEMENTED，OS／CLI 與完整多 Thread runtime NOT_RUN；本輪預覽／瀏覽器已關閉。
- 2026-11-12 trace：trace off 統一關閉正常 thread／exec／exit／wait 追蹤，讓 cat 的輸出不被核心生命週期訊息打斷；trace on 恢復追蹤。更新 shell help，保留實際錯誤診斷。以還原後 portable 工具鏈編譯 all 與 build/kernel-disk.elf 成功；CLI runtime NOT_RUN。
- 2026-11-12 網站〈例外與系統呼叫〉：依核准 A 方案加入固定架構與三情境單步解析，保留正文並補上返回差異表、規格版本與驗收邊界。來源 fa6ade4 已推送 main；VitePress build 成功，gh-pages 21f3d37 已發布，Pages 工作 43133970378 completed/success。瀏覽器、公開頁操作及 OS／CLI 檢查依指示略過（NOT_RUN）。
- 依使用者指示分階段 agent 自行 commit，主代理整合 review／分批 push；未跑項目一律保留 NOT_RUN。
- 2026-11-08：恢復剩餘 2B2、2C 與第 3–6 階段；實際演算法與依賴見 [plan.md](./plan.md#2026-11-08-剩餘階段執行規格與實際演算法)。
- 2026-11-08 的 2B2、2C 與第 3–6 階段僅做必要整合編譯與文件部署建置，runtime 驗證標示 NOT_RUN。
- 文件互動化第一輪：Block Async I/O、FD/OFD、換頁／Swap、WUFS journal 四章已分章 commit、建置部署；互動元件、參數／函式表與筆記引用已接入；互動／視覺 NOT_RUN，詳見 [plan.md](./plan.md#文件互動化第一輪2026-11-08)。
- 全站改版：Phase 1 研究／設計規範已整理。首頁與〈開始使用〉的可讀性更新已部署，其餘階段依實際進度驗收。詳見 [全站改版規劃](./plan.md#全站-visual-first-textbook-改版2026-11-08)。
- 全站改版授權網站 build／視覺／互動／mobile 驗收，範圍限網站，不新增測試程式碼。

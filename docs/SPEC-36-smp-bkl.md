# Spec 36 · 多 Hart 與 Big Kernel Lock

[第 4 章的四 Hart 架構圖](./spec/04-scheduling.md#多個-hart-怎麼分工) 說明哪些資料各自獨立。[第 6 章的競爭圖](./spec/06-synchronization-tools.md#bkl) 說明為何四個 Hart 仍可能排成一列。已完成每 Hart 佇列和身分查詢快速路徑。核心仍保留大鎖。

## 已實作的同步邊界

- [排程器](https://github.com/johnson931128/WUWAOS/blob/5ecdc8d/kernel/proc/scheduler.c) 為各 Hart 配置 FIFO 與自旋鎖。開機時尚無 online mask，先放在啟動 Hart。新工作輪流分配，執行過的工作偏好上次的 Hart。
- 閒置 Hart 從 WFI 醒來時，如果本地為空且對方至少有兩條工作，可以先移走對方隊首。兩把佇列鎖按 Hart 編號由小到大嘗試取得，反向釋放。任一把忙碌時立即釋放已取得的鎖，跳過這次移轉。跨隊移轉保留 `ready_queued`，禁止在持有佇列鎖時取得大鎖。
- [排程迴圈](https://github.com/johnson931128/WUWAOS/blob/bab83ca/kernel/proc/process.c#L1283) 持大鎖才可實際派發。若本地仍空，允許從其他佇列取走最後一條工作。`ps` 的 steals 包含兩種跨隊操作。大鎖也阻止另一個 Hart 提早恢復尚未保存完畢的上下文。
- [U-mode trap](https://github.com/johnson931128/WUWAOS/blob/c8709d5/arch/riscv/trap.S#L60-L85) 在 SIE 關閉時檢查身分查詢。執行中的 TCB 與 PCB 不會被回收，PID 和 TID 在這段期間固定。若原子讀取發現取消要求或已有啟用的中斷待處理，回到原流程。成功時寫回 a0、將 sepc 加 4，跳過取鎖和放鎖。

## 分階段測試

QEMU 10.0.13，四個 Hart，每條工作執行緒呼叫 20,000 次。依下表順序輪流執行三輪 `python3 -B tools/benchmark_bkl.py --harts 4`。取鎖次數與競爭率各自取中位數。

| 版本 | 每秒呼叫數（三輪） | 每秒呼叫數中位數 | BKL 取鎖次數 | BKL 競爭率 |
| --- | --- | ---: | ---: | ---: |
| 原版 dd15118 | 40,816 / 28,799 / 35,503 | 35,503 | 81,919 | 95.6% |
| 每 Hart 佇列 bab83ca | 36,359 / 33,554 / 26,150 | 33,554 | 82,073 | 93.9% |
| 加入快速路徑 c8709d5 | 819,408 / 1,595,717 / 847,998 | 847,998 | 1,368 | 26.1% |

只拆佇列沒有改善這組測試的吞吐量。快速路徑減少了進入大鎖的次數，剩餘的競爭率只涵蓋仍需取鎖的操作。這組數字無法證明快取命中率提高，也不能推估整體應用程式的加速倍數。

改用非阻塞嘗試取鎖（5ecdc8d）後，另跑三輪相同的四 Hart 測試，每秒分別完成 1,430,920、1,233,823、1,066,031 次呼叫。BKL 取鎖次數中位數為 1,330，競爭率中位數為 27.9%。這三輪與快速路徑版本的數據範圍重疊，無法單獨判定嘗試取鎖對吞吐量的影響。

在 POSIX 主機上，執行 `make test-scheduler-stress HOST_CC=gcc` 可驗證 7 條背景執行緒同時嘗試移轉工作時，5 萬次派發與穿插移除後所有 TCB 仍能各取回一次。此測試只驗證佇列，不模擬上下文切換。

主機測試涵蓋不連續 Hart 編號、親和性、移轉後移除及單一剩餘工作的竊取。QEMU CLI 驗證 2、3、4 Hart 直接與 Flash 開機、PID／TID 穩定性、計時器搶占與回收。Thread Stage A 和 COW 回歸通過。

## 拆鎖前的歷史基準

[取鎖程式](https://github.com/johnson931128/WUWAOS/blob/5e8baca/arch/riscv/hart.c#L24-L55) 用原子交換取得鎖。第一次失敗後，Hart 會持續讀取鎖的狀態，等鎖空出再嘗試交換。即使反覆嘗試多次，成功後也只記一次競爭。釋放時的 release 與下一次成功取鎖的 acquire 讓後續持有者看見先前的更新。

在專案根目錄執行 [benchmark_bkl.py](https://github.com/johnson931128/WUWAOS/blob/5e8baca/tools/benchmark_bkl.py) 可重做一輪測試。

```sh
python3 -B tools/benchmark_bkl.py --harts 1 2 3 4 --iters 20000
```

每個 Hart 配一條工作執行緒，每條呼叫 20,000 次 [getpid()](https://github.com/johnson931128/WUWAOS/blob/5e8baca/tests/bkl_bench_probe.c)。以下為拆鎖前既有三輪 QEMU 紀錄，各指標分別取中位數。

| Hart 數 | 總呼叫次數 | 每秒完成呼叫數 | 取鎖競爭率 | 累計等待時間（ms） |
| --- | ---: | ---: | ---: | ---: |
| 1 | 20,000 | 36,431 | 0.0% | 0.00 |
| 2 | 40,000 | 35,747 | 67.6% | 927.19 |
| 3 | 60,000 | 23,432 | 82.4% | 4,366.38 |
| 4 | 80,000 | 27,036 | 89.7% | 8,080.53 |

以第三輪四個 Hart 為例，81,575 次取鎖中有 73,169 次遇到競爭，約 89.7%。取鎖還涵蓋其他核心活動，因此分母比 80,000 大。多個 Hart 可以同時等待，累計等待時間也就能超過這一輪經過的 2,959.02 ms。

四個 Hart 的吞吐量比單 Hart 低約 26%。這組負載頻繁跨越使用者與核心邊界，結果不能直接推論純使用者態運算的效能，也無法單靠這組數據分離 QEMU 排程開銷與鎖的影響。

## 尚待驗證的工作

要進一步拆分 VM、FS 和 IPC 的鎖，應先分路徑量測等待與持鎖時間，再核對各資料的讀寫者、睡眠位置及鎖順序。跨 I/O 的操作仍使用 KernelGate。評估排程策略時，應另外記錄就緒到派發的延遲、跨 Hart 移轉次數和閒置時間。

## 延伸閱讀

- [Evaluating the Performance of Cache-Affinity Scheduling in Shared-Memory Multiprocessors](https://courses.grainger.illinois.edu/CS533/sp2023/reading_list/10e.pdf) 探討回到原處理器對快取使用的影響。
- [The Linux Scheduler: a Decade of Wasted Cores](https://people.ece.ubc.ca/sasha/papers/eurosys16-final29.pdf) 分析已有就緒工作時仍有核心閒置的原因。
- [An Analysis of Linux Scalability to Many Cores](https://www.usenix.org/conference/osdi10/analysis-linux-scalability-many-cores) 以不同負載辨識多核心擴展瓶頸。

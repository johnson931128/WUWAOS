# Spec 36 · 多 Hart、細粒度鎖與移除 Big Kernel Lock

[第 4 章的四 Hart 架構圖](./spec/04-scheduling.md#多個-hart-怎麼分工) 說明哪些資料各自獨立。[第 6 章的競爭圖](./spec/06-synchronization-tools.md#bkl) 說明為何四個 Hart 過去會排成一列。目前核心已**完全移除全域 Big Kernel Lock（BKL）**，改由共用 `SpinLock`、分層細粒度鎖、`context_switch` 持鎖交接與兩層 per-`VmSpace` 快路徑保護。

## 零 BKL 鎖分層與同步邊界

自 `8cea5e3` 至 `cafd361` 分六階段完成 BKL 移除，核心各模組依固定鎖序（由外到內）保護，禁止在持有任何 `SpinLock` 時阻塞或觸發核心態搶占（`hart_spinlock_depth() == 0` 檢查）：

1. **共用自旋鎖原語（`8cea5e3`）**：[kernel/proc/spinlock.h](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/proc/spinlock.h) 提供統一的 TTAS `SpinLock`，在 RV64 核心追蹤持有 Hart 與每 Hart `spinlock_depth`，偵測重入取鎖、非持有者釋放與持鎖睡眠；[scheduler.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/proc/scheduler.c) 的 per-Hart 佇列改用此原語。
2. **底層基礎與裝置鎖（`1d8f287`）**：
   - `uart_tx_lock` / `uart_rx_lock`（[console.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/io/console.c)）：純葉鎖，序列化 UART 輸出入；持任何自旋鎖期間的診斷輸出直接走 UART 葉鎖，不反向進入 TTY。
   - `page_lock`（[page.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/mm/page.c)）：純葉鎖，4 KiB 零填充移到放鎖後平行執行。
   - `swap_lock`（[swap.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/mm/swap.c)）、每裝置 `BlockDevice.lock`（[block.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/drivers/virtio/block.c)）、`gpu_lock`（[gpu.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/drivers/virtio/gpu.c)）、`input_lock`（[input.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/drivers/virtio/input.c)）、`irq_lock` 與每 Hart `in_handler[HART_LIMIT]`（[irq.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/arch/riscv/irq.c)）、原子 `timer` 計數與 `desktop_dirty_lock`／非阻塞 `desktop_polling`（[desktop.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/ui/desktop/desktop.c)）。
3. **行程、執行緒、上下文切換與事件（`6cf8d90`）**：
   - `proc_lock`（[thread.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/proc/thread.c) / [process.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/proc/process.c)）保護 PCB／TCB 狀態、事件來源（[event.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/proc/event.c)）、`KernelGate`（[gate.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/proc/gate.c)）與使用者同步物件（[sync.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/ipc/sync.c)）。
   - `suspend_locked()` 持 `proc_lock` 跨越 `context_switch` 切回 `scheduler_loop`，直到排程器切回 `kernel_root` 並清除 `current[hart]` 後才釋放 `proc_lock`，防止其他 Hart 提早恢復未存完的核心堆疊或回收正在退出的執行緒。
   - `poll_context_depth[HART_LIMIT]` 改為每 Hart 獨立，`finalize_dying_processes()` 與孤兒回收以 `finalizing` / `wait_claimed` 防止雙重回收。
4. **子系統鎖（`76e75fd`）**：
   - `tty_lock`（[tty.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/io/tty.c)）於放鎖後呼叫 output consumer 與 `event_source_*`；`io_lock`（[io.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/io/io.c)）保護 FD／OFD／Pipe 狀態並保留每 OFD／每 Pipe 的 `KernelGate`；`fs_batch_lock` 與原子 `orphan_candidates` 保護 [fs.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/fs/fs.c) 批次寫入佇列；`syscall.c` 於 `proc_lock` 下擷取 `cwd` 快照。
5. **移除全域 BKL（`959af75`）**：移除 [trap.S](https://github.com/johnson931128/WUWAOS/blob/cafd361/arch/riscv/trap.S)、[main.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/boot/main.c)、[hart.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/arch/riscv/hart.c) 與 `scheduler_loop` 中的 `kernel_lock_acquire` / `kernel_lock_release`，保留 `getpid`/`gettid` 免進 `trap_handler` 快路徑。
6. **每空間 VM 快路徑與精準 TLB 失效（`cafd361`）**：
   - [vm.c](https://github.com/johnson931128/WUWAOS/blob/cafd361/kernel/mm/vm.c) 以 `vm_fast_active`／`vm_global_exclusive` 與每 `VmSpace.lock` 讓不同行程的 `user_readable`/`user_writable`、常駐 `user_copy_from`/`user_copy_to`、非共享 `vm_sbrk` 與未達預算上限的按需缺頁完全並行；fork、置換、swap 與 COW 仍走獨占 `vm_gate`。
   - `hart_active_root[HART_LIMIT]` 追蹤各 Hart 當前 `satp`，單空間頁表撤銷只對實際執行該位址空間的遠端 Hart 發送 `sbi_remote_sfence`。
   - `thread_resume()` 在 PLIC 中斷啟用且無待處理 Block／GUI 輪詢、執行緒仍為 `THREAD_RUNNING` 時，略過多餘的雙次 `satp`/`sfence.vma` 與裝置輪詢。

## 多負載實測對比（移除 BKL 前後）

測試環境：WSL Ubuntu、QEMU 8.2.2（RV64 `virt`，128 MiB RAM）、Clang 18.1.3，命令為 `python3 -B tools/benchmark_bkl.py --mode <mode> --harts 1 2 3 4 --iters <N>`。

- `fault`（每行程 `sbrk(+4K)` → 按需缺頁寫入 → `sbrk(-4K)`，1,000 次／行程）：
  - **移除 BKL 前（`8cea5e3`）**：1 Hart `14,607 ops/s`（68.5 ms）→ 4 Hart `7,162 ops/s`（558.5 ms，BKL 競爭率 94.9%，4 Hart 反而慢一半）。
  - **移除 BKL + per-`VmSpace` 快路徑後（`cafd361`）**：1 Hart `39,114 ops/s`（25.6 ms）、2 Hart `70,065 ops/s`、3 Hart `90,782 ops/s`、4 Hart **`133,056 ops/s`**（30.1 ms，4 Hart 較單 Hart 加速 **3.40x**，較移除 BKL 前 4 Hart 提升 **18.6x**）。
- `pipe`（每行程獨立私有 pipe `write(1B)+read(1B)`，5,000 次／行程）：
  - **移除 BKL 前（`8cea5e3`）**：1 Hart `21,885 ops/s` → 4 Hart `20,270 ops/s`（BKL 競爭率 95.2%）。
  - **移除 BKL 後（`cafd361`）**：1 Hart `112,008 ops/s`、2 Hart `168,702 ops/s`、3 Hart `166,058 ops/s`、4 Hart **`151,708 ops/s`**（較移除 BKL 前 4 Hart 提升 **7.5x**；2–4 Hart 平台期受限於每筆 pipe 呼叫進出 `pipe_gate`／`event_source_notify` 仍取 `proc_lock`）。
- `yield`（每執行緒緊密呼叫 `yield()`，5,000 次／執行緒）：
  - **移除 BKL 前（`8cea5e3`）**：1 Hart `16,678 ops/s` → 4 Hart `20,569 ops/s`（BKL 競爭率 96.1%）。
  - **移除 BKL 後（`cafd361`）**：1 Hart `17,828 ops/s`、2 Hart `36,297 ops/s`、3 Hart `28,372 ops/s`、4 Hart **`26,133 ops/s`**（受限於 `context_switch` 交接持 `proc_lock`）。
- `getpid`（20,000 次／執行緒，走 `trap_try_identity`）：
  - **移除 BKL 後（`cafd361`）**：1 Hart `2,044,300 ops/s`、2 Hart `3,426,564 ops/s`、3 Hart `4,753,492 ops/s`、4 Hart `1,852,396 ops/s`（BKL 取鎖次數皆為 `0`，4 Hart 單輪波動受主機排程與執行緒啟動門檻影響）。

### 驗證結果（`cafd361`）

- 建置：`make -j4 all build/kernel-disk.elf build/boot-flash.img` 通過。
- 主機測試：`make test-host HOST_CC=gcc`（4 組全過）與 `make test-scheduler-stress HOST_CC=gcc`（50,000 次並發排程壓測）通過。
- QEMU 回歸：`python3 -B tools/test_thread_stage_a.py`、`make test-cow`（含 2／3 Hart 並發 COW 與 swap 回滾）、`python3 -B tools/test_kernel_cli.py`（2／3／4 Hart 直接與 Flash 開機、3 Hart pipeline、WUFS0003、Fan）全部通過。
- GUI 多視窗與長時間 SMP 壓測仍為 `NOT_RUN`。

## 早期分階段紀錄（保留歷史基準）

以下保留第一階段（per-Hart Ready Queue 與 `getpid`/`gettid` 快路徑，當時仍保留 BKL）的歷史數據。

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

## 後續可延伸的細粒度工作

全域 BKL 已完全移除；若未來要進一步提高 `pipe` 與高頻 `yield` 在 4 Hart 以上的擴展性，可將 `proc_lock` 再細分為每 TCB 狀態鎖與獨立的 `event`／`pipe` 等待鎖，並補上就緒到派發延遲與長時間多 Hart GUI 壓測。

## 延伸閱讀

- [Evaluating the Performance of Cache-Affinity Scheduling in Shared-Memory Multiprocessors](https://courses.grainger.illinois.edu/CS533/sp2023/reading_list/10e.pdf) 探討回到原處理器對快取使用的影響。
- [The Linux Scheduler: a Decade of Wasted Cores](https://people.ece.ubc.ca/sasha/papers/eurosys16-final29.pdf) 分析已有就緒工作時仍有核心閒置的原因。
- [An Analysis of Linux Scalability to Many Cores](https://www.usenix.org/conference/osdi10/analysis-linux-scalability-many-cores) 以不同負載辨識多核心擴展瓶頸。

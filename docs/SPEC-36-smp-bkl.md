# Spec 36 · 多 Hart 與 Big Kernel Lock

[第 4 章的四 Hart 架構圖](./spec/04-scheduling.md#多個-hart-怎麼分工) 說明哪些資料各自獨立。[第 6 章的競爭圖](./spec/06-synchronization-tools.md#bkl) 說明為何四個 Hart 仍可能排成一列。本規格記錄現況與量測基準，拆鎖方案尚未實作。

## 現況與量測

[取鎖程式](https://github.com/johnson931128/WUWAOS/blob/5e8baca/arch/riscv/hart.c#L24-L55) 用原子交換取得鎖。第一次失敗後，Hart 會持續讀取鎖的狀態，等鎖空出再嘗試交換。即使反覆嘗試多次，成功後也只記一次競爭。釋放時的 release 與下一次成功取鎖的 acquire 讓後續持有者看見先前的更新。

在專案根目錄執行 [benchmark_bkl.py](https://github.com/johnson931128/WUWAOS/blob/5e8baca/tools/benchmark_bkl.py) 可重做一輪測試。

```sh
python3 -B tools/benchmark_bkl.py --harts 1 2 3 4 --iters 20000
```

每個 Hart 配一條工作執行緒，每條呼叫 20,000 次 [getpid()](https://github.com/johnson931128/WUWAOS/blob/5e8baca/tests/bkl_bench_probe.c)。以下為既有三輪 QEMU 紀錄，各指標分別取中位數。

| Hart 數 | 總呼叫次數 | 每秒完成呼叫數 | 取鎖競爭率 | 累計等待時間（ms） |
| --- | ---: | ---: | ---: | ---: |
| 1 | 20,000 | 36,431 | 0.0% | 0.00 |
| 2 | 40,000 | 35,747 | 67.6% | 927.19 |
| 3 | 60,000 | 23,432 | 82.4% | 4,366.38 |
| 4 | 80,000 | 27,036 | 89.7% | 8,080.53 |

以第三輪四個 Hart 為例，81,575 次取鎖中有 73,169 次遇到競爭，約 89.7%。取鎖還涵蓋其他核心活動，因此分母比 80,000 大。多個 Hart 可以同時等待，累計等待時間也就能超過這一輪經過的 2,959.02 ms。

四個 Hart 的吞吐量比單 Hart 低約 26%。這組負載頻繁跨越使用者與核心邊界，結果不能直接推論純使用者態運算的效能，也無法單靠這組數據分離 QEMU 排程開銷與鎖的影響。

## 如何逐步縮小鎖的範圍

1. **先找出時間花在哪裡。** 依 Hart 和核心路徑分開記錄等待時間、持鎖時間與最長持鎖區段。等待久的呼叫可能只是排在長操作後面。
2. **先驗證一條短路徑。** [SYS_GETPID](https://github.com/johnson931128/WUWAOS/blob/5e8baca/kernel/syscall/syscall.c#L54-L56) 只讀目前行程的 PID。若要繞過大鎖，得先確認讀取期間 current 不會切換、PCB 不會回收，且 trap 進出成對處理鎖。只改 syscall 分派已經太晚。
3. **按共享資料拆鎖。** 先讓就緒佇列和執行緒狀態轉移由同一把排程鎖保護。再逐步分離頁框管理與檔案系統的共享狀態。每條路徑都要涵蓋所有讀寫者，訂好巢狀取鎖順序，阻塞前釋放自旋鎖。跨 I/O 的操作保留 [KernelGate](./spec/06-synchronization-tools.md)。
4. **重新量測。** 在相同主機與 QEMU 設定下各跑至少三輪，另測喚醒、退出、COW 與檔案 I/O。確認沒有重複派發、遺失喚醒或死鎖，再比較吞吐量、等待時間與單 Hart 成本。若排程鎖仍是瓶頸，再評估每個 Hart 各自維護就緒佇列及工作移轉的成本。

把自旋換成睡眠可以減少忙等，持鎖者仍然只有一個。要讓兩個 Hart 同時做不同的核心工作，關鍵是找出哪些資料可以安全地分開保護。

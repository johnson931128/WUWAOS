import{_ as d,C as o,o as p,c as h,a6 as r,E as s,j as t,w as l,a}from"./chunks/framework.DfoD60a6.js";const y=JSON.parse('{"title":"06 · 同步工具怎麼做","description":"","frontmatter":{},"headers":[],"relativePath":"spec/06-synchronization-tools.md","filePath":"spec/06-synchronization-tools.md","lastUpdated":1797224762000}'),c={name:"spec/06-synchronization-tools.md"},k={tabindex:"0"};function u(g,e,b,m,E,S){const i=o("MermaidDiagram"),n=o("SpecTerm");return p(),h("div",null,[e[12]||(e[12]=r("",9)),s(i,{source:`---
config:
  flowchart:
    useMaxWidth: false
    nodeSpacing: 16
    padding: 8
---
flowchart TB
  A["Hart 0"] -->|取得| L["Big Kernel Lock"]
  B["Hart 1"] -.->|自旋| L
  C["Hart 2"] -.->|自旋| L
  D["Hart 3"] -.->|自旋| L
  L --> E["Hart 0 執行受保護的核心程式"]
  E --> F["釋放鎖，等待者重新競爭"]
`}),e[13]||(e[13]=r("",6)),t("table",k,[e[6]||(e[6]=t("thead",null,[t("tr",null,[t("th",null,"工具"),t("th",null,"核心維護的狀態"),t("th",null,"等待、喚醒與錯誤保護")])],-1)),t("tbody",null,[t("tr",null,[t("td",null,[s(n,{term:"mutex",definition:"有一位擁有者的鎖，用來保護臨界區。持有者完成後才能解鎖。WUWAOS 用執行緒身分判斷誰有權解鎖。"},{default:l(()=>[...e[0]||(e[0]=[a("Mutex",-1)])]),_:1})]),e[1]||(e[1]=t("td",null,"目前擁有者的執行緒指標／TID",-1)),e[2]||(e[2]=t("td",null,[a("已被鎖住時加入 FIFO 等待佇列；僅擁有者可解鎖並喚醒隊首。同一執行緒重複鎖住自己回傳錯誤；若持有者意外退出，核心標記鎖已受損並讓等待者收到 "),t("code",null,"SYNC_ERR_OWNER_DIED"),a("。")],-1))]),t("tr",null,[t("td",null,[s(n,{term:"semaphore",definition:"記錄可用份數的同步物件。等到一份資源時減一，歸還或生產資源時加一。即使當下沒有等待者，已增加的份數也會保留。"},{default:l(()=>[...e[3]||(e[3]=[a("Semaphore",-1)])]),_:1})]),e[4]||(e[4]=t("td",null,"剩餘可用資源份數",-1)),e[5]||(e[5]=t("td",null,[t("code",null,"wait()"),a(" 在份數 > 0 時扣 1 立即返回，否則阻塞等待。"),t("code",null,"post()"),a(" 加 1 並喚醒隊首；即使當下無人等待，資源份數仍會被保留。")],-1))])])]),e[14]||(e[14]=t("p",null,[a("在 WUWAOS 中，兩種使用者同步物件共用 "),t("strong",null,"8 格核心表"),a("，使用者程式透過整數 "),t("code",null,"handle"),a(" 操作；尚有持有者或等待者時禁止銷毀物件。被喚醒的執行緒回到 Ready Queue 後會重新嘗試取得資源，因此喚醒順序雖是 FIFO，實際拿鎖順序仍受排程派發影響。")],-1)),e[15]||(e[15]=t("h2",{id:"核心的-gate-與事件-保護「會睡覺的長操作」",tabindex:"-1"},[a("核心的 Gate 與事件：保護「會睡覺的長操作」 "),t("a",{class:"header-anchor",href:"#核心的-gate-與事件-保護「會睡覺的長操作」","aria-label":'Permalink to "核心的 Gate 與事件：保護「會睡覺的長操作」"'},"​")],-1)),t("p",null,[e[8]||(e[8]=a("在作業系統核心內部，保護磁碟讀寫、檔案系統交易或虛擬記憶體換頁時，不能一直握著短暫的自旋鎖去睡覺（否則會死鎖或卡死所有其他 Hart）。WUWAOS 為此實作了可重入的 ",-1)),s(n,{term:"kernel-gate",definition:"核心內部用來保護操作邊界的鎖。擁有者可以配對地重複進入和離開，其他執行緒會等待或在不能睡眠的路徑收到忙碌結果。"},{default:l(()=>[...e[7]||(e[7]=[a("KernelGate",-1)])]),_:1}),e[9]||(e[9]=a("（",-1)),e[10]||(e[10]=t("code",null,"kernel/proc/gate.h",-1)),e[11]||(e[11]=a("）：",-1))]),e[16]||(e[16]=r("",4))])}const f=d(c,[["render",u]]);export{y as __pageData,f as default};

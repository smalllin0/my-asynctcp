# MyAsyncTCP

基于 **lwIP raw API** 的嵌入式**异步 TCP 服务端**组件，面向 ESP-IDF 等资源受限环境。

**lwIP tcpip 线程与业务后台线程彻底解耦**。所有 lwIP 回调只做三件事——收数据、记长度、置待办位；真正的业务回调（连接建立 / 数据到达 / 发送完成 / 错误 / 轮询 / 归还）全部由 `AsyncServer` 的**一条扫描任务**（唯一唤醒入口 `ConnOwner::wake_handler`）在 `MyBackground` 后台线程统一执行。因此业务侧可以在回调里做解析、分配内存、继续 `Append`，而不会阻塞协议栈。

---

## 特性

| 特性 | 说明 |
| :-: | --- |
| 全异步回调 | lwIP 回调零阻塞；业务回调统一在后台线程派发 |
| 对象池复用 | `ConnPool`（进程级单例，free / defer / doomed 三链）供所有连接共用，运行期不反复 `new/delete` |
| 活连接分域 | `ConnRegistry`（32 槽/段 + 32 位 live 位图）每个持有者一份：只扫自己的连接，拿不到别人的指针 |
| 防 UAF | `events_` 引用计数 + `TryClose` / `TryRelease` 三条件、`released_` 仅归还一次 |
| 零拷贝发送 | `SendPool` 只存指针 + 偏移；带 `TCP_WRITE_FLAG_COPY` 时才由 lwIP 拷贝 |
| 分段写 | 窗口不足时自动补 `TCP_WRITE_FLAG_MORE`，剩余留在池里等下一次 `tcp_sent` |
| 半关闭 | `Close()` 后仍可接收对端数据，池中剩余字节继续推完再 `tcp_close` |
| 延迟 ACK | 接收字节先累在 `ack_rx_bytes_`，在下次 `recv` / `poll` 时统一 `tcp_recved` |
| push / pull 双模式 | `kPush` 直接交付 pbuf；`kPull` 只入缓冲，由持有者 `Read` / `Peek`，适配 TLS / BIO |
| pbuf 跨线程安全释放 | 待释放 pbuf 挂 free 链，只在 tcpip 线程 `pbuf_free` |
| 接收超时 | `SetRxTimeout()` + `tcp_poll`，空闲连接自动关闭 |
| 兜底推进 | `PollHandler` 每 poll 周期检查一次：池里有货就 `Flush()`，池空就补一次 `OnDrain` |
| 扫描式分发 | 事件只在连接上置位，一趟遍历把所有位摘走；任务数与事件数、连接数都无关 |
| 字节流抽象 | `net::ITransport` 把「一条连接」压缩成 `Append/Flush/Close` + 三个回调，上层（HTTP / WS）不用 include 任何 `lwip/` 头 |
| 客户端 | `AsyncClient`：`tcp_connect` 发起连接，成功后交出 `net::ITransport`。与服务端共用同一套事件泵 / 对象池 / 状态机 / 回收时序 |

---

## 目录结构

```
include/                  公开头（INCLUDE_DIRS）
├── AsyncConnection.h     连接对象：状态机、槽位、ConnOwner、发送/拉取接口
├── AsyncServer.h         服务端：Begin/End、扫描任务、唯一唤醒入口（登记表以指针持有）
├── AsyncClient.h         客户端：Connect/Disconnect/End，成功后交出 net::ITransport
├── ITransport.h          字节流抽象（namespace net）：上层只要这个，不碰 lwIP
└── ObjPool.h             通用对象池模板 + 池节点 PoolNode（被 my-asyncwebserver 的 RequestPool 复用）

src/                      内部实现（PRIV_INCLUDE_DIRS）
├── AsyncConnection.cc    lwIP 回调、Init、关闭/归还、Append/Flush、pull 接口
├── AsyncServer.cc        accept、扫描任务、四个处理体、AcceptTask
├── AsyncClient.cc        tcp_connect、连接回调、transport 交付、客户端扫描任务
├── ConnPump.h / .cc      连接事件泵：服务端/客户端共用的「分派 + 扫描」唯一实现
├── ConnTransport.h / .cc  net::ConnTransport + net::WrapConnection（适配器，内部）
├── ConnPool.h / .cc      连接对象池（单例）：free / defer / doomed 三链 + 收缩定时器 + 清道夫任务
├── ConnRegistry.h / .cc  活连接登记表：段链 + live 位图（每个持有者一份）
├── SendPool.h / .cc      全局发送管理池：空闲链 + 每连接发送链 + ACK 推进
├── RxBuffer.h            接收缓冲：pbuf 链 + free 链（生产者 lwIP / 消费者后台）
└── LwipWrapper.h / .cc   LwipApiCall（同步注入 tcpip）+ LwipRawClose（摘回调后关闭）
```

外部依赖：

| 组件 | 用途 | 位置 |
| :-: | :-: | :-: |
| `my-background` | 后台任务队列（`Schedule` / `Clear`） | `REQUIRES` |
| `my-sysinfo` | `SystemInfo::GetMsSinceStart` / `Timeout` | `PRIV_REQUIRES` |
| `lwip` / `freertos` / `esp_netif` / `esp_timer` | 协议栈与系统设施 | `REQUIRES` |

---

## 组件模型

```text
            ┌──────────────────────── lwIP tcpip 线程 ────────────────────────┐
  网络 ───► │  tcp_recv / tcp_sent / tcp_err / tcp_poll / tcp_accept           │
            │      │  只做三件事：                                              │
            │      │   1) 数据挂进 RxBufferLink（加锁 O(1)）                    │
            │      │   2) 结算 tcp_recved + pbuf_free                          │
            │      │   3) Pend(bits)：置位 + 叫醒扫描（已在跑就只置位）          │
            │      ▼                                                          │
            │  LwipApiCall() ◄──── 同步反向注入（Flush / Close / FlushAck）     │
            └──────┬──────────────────────────────────────────────────────────┘
                   │  MyBackground 队列
                   ▼
            ┌──────────────────── MyBackground 后台线程 ──────────────────────┐
            │  Tcp<port>（扫描） / TcpAccept（建连一次） / DrainTcpPool（析构） │
            │      │  每轮：ForEachLive → Work() & kScanMask 快筛              │
            │      │        → IncPending → TakeWork 逐位处理 → Finish          │
            │      ├─► on_accept_ / on_data_ / on_error_ / on_poll_           │
            │      ├─► on_drain_ / on_release_ / on_rx_wake_                  │
            │      └─► SendPool::Ack / Clear、TryClose / TryRelease           │
            └─────────────────────────────────────────────────────────────────┘

            ┌──────────────── FreeRTOS Timer 任务 ────────────────────────────┐
            │  DrainTcpPool 定时器（CONFIG_CONNECTION_CLEAN_TIME）            │
            │      只摘链、分拣，不析构；析构交给后台 DrainTcpPool 任务          │
            └─────────────────────────────────────────────────────────────────┘
```

**三类执行上下文，职责严格分离：**

| 上下文 | 允许做的事 | 禁止做的事 |
| :-: | :-: | :-: |
| lwIP tcpip 线程 | 挂 pbuf、`tcp_recved`、`pbuf_free`、置待办位、`tcp_accept` | 业务回调、`LwipApiCall`（自死锁）、`~AsyncConnection` |
| MyBackground 后台线程 | 全部业务回调、`Append/Flush/Close`、`SendPool` 操作、析构连接 | 直接操作 `pcb_`（必须经 `LwipApiCall`） |
| 业务线程（app_main 等） | 公共 API；`Begin/End`；`WaitDrained` | 直接读写连接内部成员 |

组件用到的后台任务名：

| 任务名 | 谁排的 | 何时排 | 参数 |
| :-: | :-: | :-- | :-: |
| `Tcp<port>` | `AsyncServer::WakeTcpHandler()` | 连接置位后叫一声；`scan_running_` 保证同时最多一棒；遍历后又攒出活就返回 `true` 重排（不另排一棒） | `AsyncServer*` |
| `TcpAccept` | `AsyncServer::AcceptCb()` | 每次 accept 一条连接排一次；单次交付，返回 `false` | `server* + conn*` |
| `DrainTcpPool` | `ConnPool::ScheduleDrain()` | doomed 链非空时排；清完还有（销毁期间又被 doom / 遍历在跑被跳过）就返回 `true` 重排 | `ConnPool*` |

> 扫描任务名是**按端口生成的**（构造时 `"Tcp<port>"`，如 `Tcp80`），`End()` 用 `bg.Clear(worker_name_)`只清自己那一棒。这一点很关键：`Clear` 是按名字过滤的，若多个 `AsyncServer` 共用同一个名字，停 A 会顺带摘掉 B 排队中的扫描节点（B 不会永久停摆，但那一轮事件要等 `tcp_poll` 兜底）。`AsyncUdp` 的 `"udp<port>"` 出于同样的原因。

---

## 字节流抽象（`net::ITransport`）

`AsyncConnection` 是网络连接的具体实现的对象：能收能发、能查状态、能拿 pcb。上层应用（ HTTP /WebSocket 会话）并不需要这些——它只需要「把字节交出去、收到的字节递回来」。

`net::ITransport` 就是对字节流的抽象：

```cpp
namespace net {
class ITransport {
    bool   Append(const void* data, size_t len, uint8_t flags = 0,
                  AppendDone cb = nullptr, void* ctx = nullptr);  // false = 队列满
    size_t Flush();
    void   Close();
    void   SetRxTimeout(uint16_t seconds);

    void DataCallback (DataFn   cb, void* ctx);   // 收到字节
    void DrainCallback(DrainFn  cb, void* ctx);   // 发完了，可以继续
    void ClosedCallback(ClosedFn cb, void* ctx);  // 底层已回收，此后不得再用

    bool     IsTls() const;
    uint32_t PeerIp() const;     			 	// 网络字节序IP
    uint16_t PeerPort() const;
};
}
```

获取方法：

```cpp
#include "ITransport.h"

net::ITransport* t = net::WrapConnection(conn);   // 明文 TCP
// 上层只认 ITransport*，HTTPS 那边由 my-tls 提供同名接口的实现
```

三条必须遵守的语义：

| 语义 | 含义 |
|:-:|---|
| **`Append` 返回 `false` 就是背压** | 发送池满。调用方必须原地保住这块数据，等 `DrainCallback` 来了再重试，**不能**当作已发送 |
| **回调式而非阻塞式** | 没有 `read()/write()`。数据到达与队列排空都是回调，全部在 `MyBackground` 线程上执行 |
| **回调可用 `nullptr` 摘掉** | 这是"会话被回收"与"连接被回收"两条生命周期解耦的前提 |

所有权：`WrapConnection()` 返回的对象由**调用方 `delete`**；它的析构只摘回调，**不关闭** `conn` —— 连接是 `AsyncServer` / 连接池的资产，会话只是观察者之一。

`IsTls()` 在这里恒为 `false`。TLS 版本的适配器（`net::WrapTls`）住在 `my-tls`，因为它需要依赖 `TlsConnection`；两个适配器对上层是同一种东西。

---

## 核心组件

### 1. `AsyncConnection` — 连接对象

`ConnPool` 是友元，连接头文件不暴露池的实现。

- **回调注册**：`OnData / OnError / OnPoll / OnRelease / OnDrain / OnRxWake`，全部是「函数指针 + `void*` 上下文」，零 `std::function` 开销。`OnConnect` 的注册入口目前被注释（无客户端路径）。
- **发送**：`Append()` 只入 `SendPool`；带 `TCP_WRITE_FLAG_COPY` **且不带 `MORE`** 时顺带 `Flush()` 一次。两个位同时给出时 `MORE` 优先——它的意思就是"后面还有，先攒着"，此时每片都推会把攒批废掉（`WebSocket::Pump` / `HttpResponse::Write(more=true)` 靠这条把整批塞完再统一 `tcp_output`）。
- **关闭**：`Close()` = 切状态 + `Flush()` + 试关；真正的 `tcp_close` 在 `TryClose()` 三条件齐备时执行。
- **诊断**：`GetRemotePort()` / `GetRemoteIp()` 两个只读接口（后者返回网络字节序）。

**`ConnOwner` —— 连接与持有者的唯一纽带**

```cpp
struct ConnOwner {
    bool (*wake_handler)(void* ctx){nullptr};
    void* ctx{nullptr};
    bool Wake() const { return wake_handler && wake_handler(ctx); }
};
```

连接只认识这张表，不认识 `AsyncServer`。`Init(pcb, registry, owner)` 时填入，`Pend()` 只管叫 `Wake()`。用函数指针而不是虚函数，是因为对象走 placement new + 固定槽复用，装 vptr 不划算；只有一个 `wake_handler`，是因为"置了哪几位"已经记在 `work_` 上，唤醒只需要说"有活了"。

### 2. 发送池 `SendPool` — 空闲链 + 每连接发送链

```cpp
struct Chunk {
    AsyncConnection* conn;   // 归属连接
    const void*      data;   // 数据源（no-copy 时由调用方保活）
    size_t           len;    // 总长度
    size_t           sent;   // 已 tcp_write 长度
    size_t           acked;  // 已被对端 ACK 长度
    void*            ctx;
    CompeleteCb      cb;     // 完成回调（Finish 时以 acked 触发）
    uint8_t          flag;   // TCP_WRITE_FLAG_COPY / MORE
    Chunk*           next_;  // 链指针：空闲链 或 某连接的发送链
};
```

Chunk 共 `CONFIG_SEND_POOL_CHUNK`（默认 24）块，构造时一次性串成空闲链，此后只在两条链之间**迁移**，不复制、不重建：

```
free_   ──→ [ ]──→[ ]──→[ ]      ← Append 摘链头
conn A  ──→ [ ]──→[ ]            ← 只有本连接看得到这条链
conn B  ──→ [ ]
```

| 接口 | 复杂度 | 说明 |
| :-: | :-: | --- |
| `Append(conn, …)` | O(1) | 空闲链摘头 → 挂到 `conn->tx_tail_`；空闲链空即返回 `false`，**不打日志** |
| `Ack(conn, size)` | O(本连接块数) | 一趟走完本连接链，整块确认完的摘下，出锁后逐块 `Finish()` |
| `Clear(conn)` | O(本连接块数) | 整链摘下，出锁后逐块 `Finish()` 并压回空闲链 |
| `HasChunk(conn)` | **O(1)，不取锁** | 读 `conn->tx_count_`（原子计数） |
| `ForEach(conn, fn)` | O(本连接块数) | 整个遍历在锁内，`fn` 必须 noexcept、不可重入本池 |

- 链头挂在连接对象上：`AsyncConnection::tx_head_ / tx_tail_ / tx_count_`，`friend class SendPool`。所以按连接的操作（`Ack` / `Clear` / `HasChunk` / `Flush`）都不再扫全表。
- 装载用 `Reset()`、结算用 `Finish()`，**不靠构造/析构**：槽位永不重建，只有 `Finish()` 过的块才能压回空闲链。
- `Ack` / `Clear` 都是"锁内摘链 → 锁外 `Finish()`"，所以**完成回调里可以再 `Append`**。
- 容量仍是全局 24 块共享，单条连接理论上能吃光（`tx_count_` 现成，要做 per-conn 配额在这里加）。

### 3. 接收缓冲 `RxBufferLink`（`RxBuffer.h`）

单锁保护的双链，是两线程之间唯一的数据通道：

| 字段 | 含义 |
| --- | --- |
| `rx_head / rx_tail` | 未读 pbuf 链 |
| `free_head / free_tail` | 待释放 pbuf 链（只能 tcpip 线程 `PbufFree`） |
| `total_len` | 未读字节总数 |
| `cur_offset` | 头节点内已读偏移 |

接口：`PushBack`（生产者）、`GetPbuf`（整链摘走）、`Peek` / `Pop`（消费）、`DropAll`、`PbufFree`（tcpip 线程回收）、`Size`、`Init`。

> 遍历一律用 `len` 逐节推进，**不要相信 `tot_len`**：链表的后续节点被别人摘过之后 `tot_len` 会失真。
> 回调交给业务的 `data` 指向 pbuf 内部内存，回调返回后即进入 free 链，需要留存必须自己拷贝。

### 4. `LwipWrapper`

| 函数 | 作用 |
| --- | --- |
| `LwipApiCall(ctx, fn)` | 同步把 `fn` 注入 tcpip 线程执行并等待返回；**不能在 tcpip 线程调用** |
| `LwipRawClose(tcp_pcb*& pcb)` | 摘掉 arg/recv/sent/err/poll 后 `tcp_close`，失败降级 `tcp_abort`，入参置空；**只能 tcpip 线程调用** |

### 5. `ConnPool` — 连接对象池（单例）

`GetInstance()` 返回**故意泄漏**的单例：析构要切 tcpip 线程关 pcb、还要停定时器等后台清理，静态析构阶段做这些可能永远等不到。池解决的是堆抖动，而堆是全局的，所以整个进程只有一份。

三条链 + 一个定时器：

```
Allocate ──► free_ ──(空)──► heap_caps_malloc + placement new
   ▲            ▲
   │            │ CommitRecycle（下一个取用者/收缩前）
   │          defer_
   │            ▲
   │       DeferRecycle（TryRelease，先 DetachSlot 清位）
   │
ReapPoolStep ──► doomed_ ──► DrainTcpPool 任务：~AsyncConnection + heap_caps_free
```

| 动作 | 谁调 | 做什么 |
| --- | --- | --- |
| `Allocate(registry)` | `AcceptCb`（tcpip） | `StartReaper` → `CommitRecycle` → 复用或新建 → `registry.Adopt()` |
| `DeferRecycle(conn)` | `TryRelease()` | `DetachSlot()` 清登记位，再挂 defer 链，**不立即可复用** |
| `CommitRecycle()` | `Allocate` / 收缩前 | `Scanning()` 为真直接返回；否则把 defer 链整段搬回 free 链 |
| `ReapPoolStep()` | 定时器任务 | 摘空闲链、保留 `KEEP` 个，其余 `ReleaseSlot` 后挂 doomed，再排清道夫 |
| `DestroyDoomed()` | 后台任务 | `Scanning()` 为真返回；否则整链摘下逐个析构 |
| `DestroyNow(conn)` | `ConnRegistry::Release()` | 立即析构（停服强制清理路径） |
| `ClearSlotsCache(reg)` | `Release()` | 把池中对象上指向本表的槽位信息抹掉，防旧遍历认错 |

为什么归还先进 defer 而不是直接 free：归还者的调用栈可能还在用这个对象，直接复用等于自己改自己。提交点放在**下一个取用者**（或收缩前），语义上等价于"上一轮扫描结束"。

收缩定时器（`CONFIG_CONNECTION_CLEAN_TIME`，默认 30s）**只摘链不析构**：`~AsyncConnection` 会 `LwipApiCall` 反向切 tcpip 并等待，在 timer 守护任务里做会拖垮所有软件定时器。析构交给 `DrainTcpPool` 后台任务，doomed 没清干净就自己再排一棒。

### 6. `ConnRegistry` — 活连接登记表（每个持有者一份）

池只管对象的来去，**不管谁活着**。活连接登记在 `ConnRegistry` 里，一个持有者（当前是 `AsyncServer`）一份：

- **扫描成本 ∝ 自己的连接数**：`ForEachLive` 只走自己的段链。
- **指针隔离**：一个服务物理上拿不到另一个服务的 `AsyncConnection*`。
- **段（32 槽）是最小分配单位**，一段正好对应一个 `uint32_t` 位图；遍历用 `ctz` 逐位跳，空段零成本。

| 动作 | 语义 |
| --- | --- |
| `Adopt(conn)` | 落位。同段只 `Reattach` 置位；来自别的持有者先从旧段摘干净再 `Attach` |
| `Detach(conn)` | 只清位、`alive_--`（对象进池等复用），指针留槽 |
| `UnRegister(conn)` | 清位 + 撤指针（对象即将销毁），只给收缩 / 停服用 |
| `Release()` | 交还整条段链：先强制清掉残留活连接、抹掉池中对象的槽位缓存，再 `ReleaseSegs()` |

`Attach()` 的发布顺序是「先写槽指针，再置位」，反过来的话读者会看到"位是新的、指针还是空的"，把连接漏掉。
`ForEachLive` 快照位图后对槽位**判空**，防御"位比指针新"的中间态。

> 「有没有遍历在跑」的计数器是**全局静态**的（`ConnRegistry::Scanning()`），不能按表分开：对象缓存是共享的，任何一处遍历期间放出来的复用对象都可能被那条遍历的旧快照认错。`CommitRecycle` / `DestroyDoomed` / `Release` 都用它做闸门。

### 7. `AsyncServer` — 服务端

`Begin()` 经 `LwipApiCall` 在 tcpip 线程完成 `tcp_new_ip_type(V4) → tcp_bind → tcp_listen_with_backlog(CONFIG_SERVER_BACKLOG_LEN) → tcp_accept`；成功后 `ConnPool::StartReaper()`。未设置 `OnAccept` 会直接报错返回，可重复 `End/Begin`。

`End()` 是四步停服协议：

```
1. stopping_ = true                  ← 此后 Pend 唤醒一律失败、AcceptCb 直接 abort
2. bg.Clear(worker_name_)            ← 摘掉排队中的那一棒（"Tcp<port>"，只清自己），
                                       并给正在跑的那一棒打 cancelled（它的重排作废）
   等 scan_nodes_ 归零                 ← 节点析构时 DropTcpScan 才减计数，所以这里等的是
                                       "当前这一棒收尾"（≤1 趟遍历），不再循环补清
   scan_running_ = false             ← 兜底归零
3. LwipApiCall：tcp_accept(nullptr) + tcp_close(监听 pcb)
4. registry_->CloseAll()             ← 每条连接 Shutdown()
   registry_->WaitDrained(500)       ← 等 alive_ 归零且无遍历
   registry_->Release()              ← 放段；有残留则强制销毁
```

第 2 步是 requeue 之后必须补的：`Clear()` 看不见"正在执行的那一个"，而它结束前会把节点挂回队尾 —— 节点落在 `Clear()` 之后残留，等第 4 步 `registry_->Release()` 之后再跑就是 UAF。

等的是**节点计数 `scan_nodes_` 归零**，不是 `scan_running_`：任务在收尾时会先 `store(false)`交还标记、再去复查一遍 registry，这段窗口里标记是 false 但节点还活着。只看标记就会在它遍历 `registry_` 的时候提前放行。

计数还有个作用：收尾"交还 → 复查 → 抢回"失败时，说明已经有新的一棒被排出来了，旧节点析构不能把新节点持有的标记抹掉（否则新节点在"无人持有"状态下扫描，同样会导致上面的提前放行）。`DropTcpScan` 只在 `scan_nodes_` 减到 0 时才清 `scan_running_`。

accept 成功后的路径（全在 tcpip 线程）：池里取对象 → `Init()`（挂 lwIP 回调、清全部状态）→ `SetNoDelay` → 置 `k_Established` → `IncPending()` → 排 `TcpAccept` 到后台。排不上就 `LwipRawClose` + 置 `k_Closed` + `DecPending` + `DeferRecycle`，不泄漏 pcb。

`AcceptTask::Run()` 调业务 `on_accept_`，返回前补一次 `Pend(kWorkRecv)`：业务回调安装之前到达的字节已经在 `buffer_link_` 里，这一下把它们交付出去。它恒返回 `false` —— accept 是单次交付，交付完节点就该析构。

---

## 扫描任务与事件位

连接上只有一组待办位（`WorkBit`），lwIP 回调 `Pend(bits)` 置位并叫醒；扫描任务不带连接指针，一趟遍历把每条连接欠的位一次摘走。

| 位 | 值 | 谁置 | 处理体 | 处理内容 |
| :-: | :-: | :-: | :-: | --- |
| `kWorkRecv` | `1<<0` | `tcp_recv` / `tcp_poll` | `RecvHandler` | push：整链交付 `on_data_`；pull：缓冲区非空则 `on_rx_wake_` |
| `kWorkSent` | `1<<1` | `tcp_sent` | `SentHandler` | 把 `ack_tx_bytes_` 摊到 chunk 上 → 池空 `on_drain_`，否则 `Flush()` |
| `kWorkPoll` | `1<<2` | `tcp_poll` | `PollHandler` | 接收超时 `Close()` + 兜底重驱动 + `on_poll_` |
| `kWorkError` | `1<<3` | `tcp_err` | `ErrorHandler` | `SendPool::Clear` + `on_error_(err_code_)` |
| `kWorkClose` | `1<<4` | 收到对端 FIN | `ErrorHandler` | **无正文**，只为把连接拉进这一轮，让 `Finish()` 里的 `TryClose` 跑一次 |
| `kWorkConnected` | `1<<5` | 客户端连接成功（当前未使用） | `ErrorHandler` | 置 `k_Established` + `on_connect_` |

扫描任务的骨架（`src/AsyncServer.cc`）：

```cpp
bool AsyncServer::TcpScanTask(void* arg)
{
    auto* server = static_cast<AsyncServer*>(arg);
    if (!server) return false;
    if (server->stopping_.load()) {                    // 停止中：registry_ 可能正在释放
        server->scan_running_.store(false);
        return false;
    }

    // 整趟持有 scan_running_：同一时刻只有一个扫描节点，重排也不会和
    // "新排的那一棒"抢着消费同一批工作位
    bool more = false;
    server->registry_->ForEachLive([server, &more](AsyncConnection* conn) {
        if (!(conn->Work() & kScanMask)) return;   // 快筛：一位都没有，连计数都不动

        conn->IncPending();                        // 进场：本轮内不会被回收

        // TakeWork 返回"摘之前的整字"，必须与掩码相与才是这一位
        const uint32_t connected = conn->TakeWork(kWorkConnected) & kWorkConnected;
        if (connected) server->ErrorHandler(conn, connected);

        if (conn->TakeWork(kWorkRecv) & kWorkRecv) server->RecvHandler(conn);
        if (conn->TakeWork(kWorkSent) & kWorkSent) server->SentHandler(conn);

        const uint32_t fatal = conn->TakeWork(kWorkError | kWorkClose)
                             & (kWorkError | kWorkClose);
        const bool     polled = (conn->TakeWork(kWorkPoll) & kWorkPoll) != 0;
        if (polled && !fatal) server->PollHandler(conn);
        if (fatal) server->ErrorHandler(conn, fatal);

        // 收尾前读：之后对象可能已被 DeferRecycle 复用到别的连接上
        if (conn->Work() & kScanMask) more = true;  // 业务回调里又 Pend 了一次

        Finish(conn);                              // DecPending → TryClose → TryRelease
    });

    if (server->stopping_.load()) { server->scan_running_.store(false); return false; }
    if (more) return true;                         // 还有活：重排，标记继续持有

    server->scan_running_.store(false);            // 先交还，再复查抢回
    if (server->AnyPendingWork() &&
        !server->scan_running_.exchange(true)) return true;
    return false;
}
```

**`TakeWork` 的返回值必须掩码**，这是踩过的坑：它返回 `fetch_and` 之前的**整字**，直接当布尔用会把别的位当成自己。典型后果是 `fatal` 里混进 `kWorkPoll`，于是 `if (polled && !fatal)` 永假 —— 轮询、接收超时、兜底重驱动三条全失效，表现为"连接不报错也不再推进，系统空转"。

**顺序不是随手排的：**

- **建立最先**：业务要先拿到连接对象，同一轮的数据交付才有落点；"刚连上就出错"时也保证 `on_error_` 有对象可清。
- **收 → 发**：先把已到的字节交付，再摊 ACK；`SentHandler` 里可能 `Flush()` 新数据，顺序反了会多一次 `tcp_write`。
- **错 / 关最后**：终结性事件放前面会让本该交付的字节丢掉，也会让 `on_poll_` 打在一个已死的 pcb 上。

**为什么只有一条任务：**

1. 单核上四类事件本来就不可能并行，"按事件分任务"换来的只是同一批连接被遍历四遍、四套在跑标志、四次唤醒。
2. **电平触发**：位一直留着直到被 `fetch_and` 摘走，摘走之后新置的位进下一轮。不存在"因为正在处理而丢事件"，也就不需要"叫醒补一次"。
3. **回收点唯一**：`DecPending + TryClose + TryRelease` 只在 `Finish()` 一处，任何一轮扫描都能把关闭推完。
4. **不常驻**：不靠"析构里再排自己"续命，驱动源是 `tcp_poll` + 各事件，空闲时零开销。
5. **业务回调同步执行**：`on_data_ / on_poll_ / on_error_` 都跑在扫描任务里，一条连接阻塞会拖住所有连接；耗时解析请自行投递到别的任务。

---

## 连接状态机

```
k_Idle ──Init()──► k_Initialized ──accept 成功──► k_Established

k_Established ──收到对端 FIN──► k_HalfClosedRemote ──本端 Close()──► k_Closing
k_Established ──本端 Close()──► k_HalfClosedLocal ──收到对端 FIN──► k_Closing
                （k_HalfClosedLocal 期间仍可接收数据、仍可 Flush）

k_Closing ──池空 && events_==0──► k_Closed ──TryRelease()──► k_Recycled（进 defer 链）
任意状态 ──tcp_err──► k_Closed
```

可写性由两个判据控制：

| 判据 | 允许的状态 |
| --- | --- |
| `CanAppend()` | `k_Established`、`k_HalfClosedRemote` |
| `CanFlush()` | `k_Established`、`k_HalfClosedRemote`、`k_HalfClosedLocal`、`k_Closing`、`k_TlsClosing` |

即：`Close()` 之后不能再追加新数据，但**已经在池里的字节能继续推出去**，这才是"优雅关闭"。

`TryClose()` 执行真实 `tcp_close` 的三个必要条件（缺一即推迟）：

1. `state ∈ {k_HalfClosedLocal, k_Closing}`
2. `SendPool` 中本连接已无 chunk
3. `events_ == 0`（没有扫描任务正持有该对象）

`TryRelease()` 的条件是 `k_Closed && events_ == 0`，并用 `released_` 保证只走一次。

---

## 快速开始

```cpp
#include "AsyncServer.h"
#include "esp_log.h"

// 业务回调：全部在后台线程执行
static void OnAccept(void* arg, AsyncConnection* conn)
{
    ESP_LOGI("app", "client :%u connected", conn->GetRemotePort());

    conn->OnData([](void* arg, void* data, size_t len) {
        auto* c = static_cast<AsyncConnection*>(arg);
        // 回显：no-copy 需要自己保活，这里用 COPY 最省心
        if (!c->Append(data, len, TCP_WRITE_FLAG_COPY)) {
            ESP_LOGW("app", "append failed（发送池满？）");
        }
    }, conn);

    conn->OnDrain([](void* arg) {
        // 本连接在 SendPool 中的 chunk 已全部被 ACK，可发下一批
    }, nullptr);

    conn->OnError([](void* arg, err_t err) {
        ESP_LOGW("app", "conn error: %d", (int)err);
    }, nullptr);

    conn->SetNoDelay(true);     // 关 Nagle，小包低延迟
    conn->SetRxTimeout(30);     // 30s 无数据自动关闭（0 = 不启用）
}

extern "C" void app_main(void)
{
    static AsyncServer server(8080);        // 0.0.0.0:8080
    server.OnAccept(OnAccept, nullptr);     // 注意第二个参数是业务上下文
    server.SetNoDelay(true);                // 新连接的默认 Nagle 策略
    server.Begin();
}
```

要点：

- `OnAccept` 必须在 `Begin()` 之前设置，否则 `Begin()` 直接失败返回。
- `server` 必须是**静态或堆**对象：它的地址会被连接（`ConnOwner::ctx`）长期引用。
- `End()` 只停服务、不销毁登记表，允许停完再 `Begin()`；对象析构时才会 `delete registry_`。

---

## 客户端（`AsyncClient`）

```cpp
#include "AsyncClient.h"
#include "esp_log.h"
#include <cstring>

// 连接就绪：跑在后台线程，与 AsyncServer 的 OnAccept 同一条线程
static void OnReady(void* arg, net::ITransport* t)
{
    // 连接被回收时通知：此刻适配器已经没用，可以 delete
    t->ClosedCallback([](void* ctx) {
        delete static_cast<net::ITransport*>(ctx);
    }, t);

    const char* req = "GET / HTTP/1.1\r\nHost: 192.168.4.1\r\nConnection: close\r\n\r\n";
    if (!t->Append(req, std::strlen(req), net::kWriteCopy)) {
        ESP_LOGW("app", "append failed");
    }
    t->Flush();
}

// 建立阶段失败：此时还没有 transport
static void OnFail(void* arg, err_t err)
{
    ESP_LOGW("app", "connect failed: %d", (int)err);
}

extern "C" void app_main(void)
{
    static AsyncClient client;                // 静态或堆：地址会被连接长期引用
    client.OnReady(OnReady);                  // 必须在 Connect 之前设置
    client.OnFail(OnFail);
    client.SetNoDelay(true);
    client.Connect("192.168.4.1", 8080);      // 不阻塞；结果走 OnReady / OnFail
}
```

要点：

- **成功只给 `net::ITransport*`，不给 `AsyncConnection*`。** 这是刻意的：上层拿不到 pcb，
  也就没法绕过这层约定；明文与 TLS 的区别只体现在"谁包装、什么时候交付"。
- **`transport` 的生命周期以 `ClosedCallback` 为界。** 适配器析构**只摘回调、不关连接**，
  所以顺序必须是 `Close()` → 等 `ClosedCallback` → `delete`。
- **一条连接一个 `AsyncClient`。** 交出 transport 之后本对象就不再持有它，只保留登记表；
  要连第二条就再建一个 —— 连接名（`Cli<序号>`）与扫描任务天然分开，`Clear` 不会互相误伤。
- **`Connect()` 返回 `false` 表示连"发起"都没成功**（无路由 / 内存不足 / 已有连接在建立中），
  这时不会触发任何回调。SYN 发出去之后的失败（RST、重传超时）才走 `OnFail`。
- **`~AsyncClient()` 会 `End()`**：关掉名下所有连接并等它们归还。正常返回时所有
  `ClosedCallback` 都已跑完，此时 `delete transport` 是安全的。顺序上要**先处理 transport，
  再销毁 `AsyncClient`**。

把 `transport` 直接交给 `aw::HttpClient` / `aw::WsClient` 就是完整的 HTTP / WebSocket 客户端
—— 那两层只认 `Append/Flush/Close`，不需要知道这条连接是明文还是 TLS。

### TLS 客户端：通过"第二阶段"接进来

TCP 建链成功不等于连接可用。TLS 还要再握一次手，而握手是异步推进的 —— 如果这时就把
一条"还要握手"的 `ITransport` 交出去，上层拿到的 `OnReady` 就是假的。所以这里把
"建链 → 可用"之间留成一段可插拔的**第二阶段**（`net::StageFn` / `net::StageSink`）：

```cpp
#include "my_tls.h"          // 见 my-tls：AsyncTlsClient 是这一段的现成实现

static AsyncTlsClient client("example.com", /*handshake_timeout_s=*/10);
// 一个对象一条连接；要连第二个域名就再建一个，域名各带各的

extern "C" void app_main(void)
{
    // 控制面：进程一次，解析 CA / 建 ssl_config 模板 / 握手闸门
    TlsClient::GetInstance().Begin(TlsClientConfig{});   // 默认 verify + IDF 证书包

    client.OnReady(OnReady);        // 建链 + 握手都成功，此刻能收发明文
    client.OnFail(OnFail);          // 证书不对 / 握手超时 / 握手中途被关
    client.Connect("93.184.216.34", 443);
}
```

`OnReady` 拿到的就是普通 `net::ITransport*`（`IsTls()` 为 true），`aw::HttpClient`
一行都不用改。要点：

- 底层机制是 `SetStage(net::StageFn, void*)`（本例的 `AsyncTlsClient` 内部替你调）；
  只有**运行期要在明文 / TLS 之间切换**时才需要直接用它，例如 MQTT 的 `use_tls`。
- **`SetStage` 与 `SetTransportFn` 互斥**：设了 stage 就不再走 `TransportFn`。
- **失败只有 `OnFail` 一条出口**，不会先给一条假的 Ready 再补一个关闭。具体原因看日志
  与 `TlsClient::LastError()`；`err` 是 `ERR_ABRT`（TLS 层拒了）、`ERR_TIMEOUT`（握手超时）
  或 `ERR_CLSD`（握手期间连接没了）。
- **一个 `TlsClientStage` 同时只服务一条连接**（与 `AsyncClient` 的"一次一条"对齐）。
  上一轮还没收尾时 `Run` 会拒新连接并报 `ERR_USE`。
- **多域名**：`cfg.hostname` 只是默认值。要给这条连接换个域名，在 `Connect()` 前调
  `stage.SetHostname("other.example.org")`（`nullptr` = 回到默认，`""` = 不带名字）。
  不同 stage 各带自己的名字可以并发，底层共用一份 TLS 配置模板。详见 my-tls README。
- **握手超时默认 15s**，打在连接的 `tcp_poll` 上（粒度是百毫秒级，不是精确定时器），
  不另起定时器。`TlsClientStage::SetHandshakeTimeout(0)` 可以关掉。

这也是服务端 `if (!tls_enabled_) Attach(明文) else Attach(TLS)` 那个分叉的客户端版本：
**分叉只发生在创建侧，上层一条 `if` 都不用加。**

---

## API 参考

### `AsyncServer`

| 接口 | 线程 | 说明 |
| --- | :-: | --- |
| `AsyncServer(ip_addr_t addr, uint16_t port)` / `AsyncServer(uint16_t port)` | 任意 | 后者等价于 `0.0.0.0` |
| `Begin()` | 非 tcpip | 建监听 pcb 并挂 accept；重复调用报错 |
| `End()` | 非 tcpip | 四步停服，最长阻塞约 500ms（`WaitDrained`） |
| `OnAccept(ConnectCb, void* arg)` | 任意 | 新连接回调；`arg` 必填（可传 `nullptr`） |
| `SetNoDelay(bool)` | 任意 | 新连接的默认 Nagle 策略，在 `Init` 之后应用 |
| `~AsyncServer()` | 任意 | `End()` + `delete registry_` |

### `AsyncClient`

| 接口 | 线程 | 说明 |
| --- | :-: | --- |
| `AsyncClient()` | 任意 | 构造时不建 pcb，第一次 `Connect()` 才分配 |
| `OnReady(ClientReadyCb, void* arg)` | 任意 | **必须在 `Connect` 之前设置**；成功后交出 `net::ITransport*`（回调里负责 delete） |
| `OnFail(ClientFailCb, void* arg)` | 任意 | 建立阶段失败（RST / 重传超时 / 包装失败）；可选 |
| `SetTransportFn(TransportFn, void* arg)` | 任意 | transport 包装方式，默认 `net::WrapConnection`；仅在未设 `SetStage` 时生效 |
| `SetStage(net::StageFn, void* arg)` | 任意 | 第二阶段（TLS 握手）：建链后不立即交付，由 stage 调 `ready` / `failed` |
| `SetNoDelay(bool)` | 任意 | 连接建立后立即应用；需在 `Connect` 之前调用 |
| `Connect(ip_addr_t, port)` / `Connect(const char* ip, port)` | 任意 | 发起连接，不阻塞。`false` = 发起失败（**不触发回调**） |
| `Disconnect()` | 任意 | 取消尚未建立的连接；已交付的由调用方通过 transport 关闭 |
| `IsConnecting()` | 任意 | SYN 已发、还没 `OnReady` / `OnFail` |
| `End()` | 非 tcpip | 关掉名下所有连接并等归还；正常返回时 `ClosedCallback` 已全部跑完 |
| `~AsyncClient()` | 任意 | `End()` + `delete registry_` |

### `AsyncConnection`

| 接口 | 线程 | 说明 |
| --- | :-: | --- |
| `Append(data, len, apiflags, cb, ctx)` | 非 tcpip | 入发送池；带 `COPY` 且不带 `MORE` 时立即 `Flush()`；状态不允许或池满返回 `false` |
| `Flush()` | 非 tcpip | 把本连接在池中的待发数据写进 lwIP 并 `tcp_output`，返回本次写入字节数 |
| `Close()` | 非 tcpip | 发起关闭：切半关闭态 → `Flush()` → `TryClose()`；重复调用幂等 |
| `SetNoDelay(bool)` | 任意 | 开关 Nagle（`pcb_` 为空时静默返回） |
| `SetRxTimeout(uint16_t sec)` | 任意 | 接收空闲超时；`0` 关闭 |
| `OnData / OnError / OnPoll / OnDrain / OnRxWake` | 任意 | 注册业务回调（`Init()` 时全部清空） |
| `OnRelease(cb, arg)` | 任意 | 连接即将归还池时回调；`arg` 必填 |
| `GetRemotePort()` | 任意 | 对端端口（`pcb_` 为空返回 0） |
| `GetRemoteIp()` | 任意 | 对端 IPv4，**网络字节序**（`pcb_` 为空或非 IPv4 返回 0） |

### 拉取模式（`kPull`，给 TLS / BIO 这类自己控节奏的持有者）

| 接口 | 线程 | 说明 |
| --- | :-: | --- |
| `SetRxMode(RxMode_t)` | 非 tcpip | `kPush`（默认）/ `kPull`；切成 `kPull` 会立刻补一次门铃，把已缓冲字节交出去 |
| `Peek(dst, len)` | 任意 | 只读不取 |
| `Read(dst, len)` | 任意 | 取走并累加 `ack_rx_bytes_`，**不立刻** `tcp_recved` |
| `FlushAck()` | 非 tcpip | 把累计待 ACK 字节一次性 `tcp_recved`，返回本次确认数 |
| `OnRxWake(cb, arg)` | 任意 | `kPull` 下"缓冲里有数据"的通知；回调里可 `Read` / `FlushAck`，不要阻塞到下一次唤醒 |

`Read` 与 `FlushAck` 拆开是为 TLS：一次 `mbedtls_ssl_read` 会反复取 5 字节头再取整条记录，
若每次 `Read` 都 `LwipApiCall`，一次解密要切几十次 tcpip 线程；现在只在末尾 `FlushAck` 一次。

### 待办位协议（`AsyncServer` 内部使用，公开以免私有头泄漏）

| 接口 | 说明 |
| :-: | --- |
| `Pend(bits)` | 置位 + `ConnOwner::Wake()`；返回 `false` 表示入队失败（队列满 / 正在停服） |
| `Work()` | 读当前位（只看不摘） |
| `TakeWork(mask)` | `fetch_and(~mask)`，**返回摘之前的值**，与 `mask` 相与才是本次拿到的位 |

### 回调签名

```cpp
using DataCb      = void (*)(void* arg, void* data, size_t len);   // 数据到达（后台）
using ConnectCb   = void (*)(void* arg, AsyncConnection* c);       // 新连接
using ErrorCb     = void (*)(void* arg, err_t error);              // 连接错误
using PollCb      = void (*)(void* arg);                           // 周期轮询
using ReleaseCb   = void (*)(void* arg);                           // 即将归还池
using DrainCb     = void (*)(void* arg);                           // 发送队列排空
using RxWakeCb    = void (*)(void* arg);                           // pull 模式门铃
using CompeleteCb = void (*)(void* ctx, size_t sent);              // 单个 Chunk 完成
```

### `SendPool` / `ConnRegistry` / `ConnPool`

这三个是内部组件，不对外暴露（`src/` 下），接口见上文各节。

---

## 关键流程

### 接收路径

1. `tcp_recv`（tcpip）：先结算上一轮累计的 `ack_rx_bytes_` 为 `tcp_recved`，并 `PbufFree()` 释放已结束生命周期的 pbuf。
2. 有数据 → `HandleReceiveEvent` → `RxBufferLink::PushBack`，更新 `last_rx_ms_`，`Pend(kWorkRecv)`。
3. `tcp_recv(pb == nullptr)` 表示对端 FIN：`k_HalfClosedLocal → k_Closing` 并 `Pend(kWorkClose)`；`k_Established → k_HalfClosedRemote`（等业务决定是否关）。
4. 后台 `RecvHandler`：push 模式 `GetPbuf` 摘整链 → 逐节点 `on_data_` → `ack_rx_bytes_ += total` → `PushBackToFree`；pull 模式只在缓冲非空时响 `on_rx_wake_`。
5. 扫描收尾 `Finish()`：`DecPending → TryClose → TryRelease`。

### 发送路径

1. `Append()` → `SendPool::Append` 入本连接发送链；带 `COPY` 时立刻 `Flush()`。
2. `Flush()` → `LwipApiCall` 进 tcpip：取 `tcp_sndbuf` 快照 → `ForEach` 只遍历本连接那条链 → `tcp_write`（窗口不足补 `TCP_WRITE_FLAG_MORE`）→ 有写入则 `tcp_output`。
3. `tcp_write` 返回非 `ERR_OK`（典型 `ERR_MEM`）立即终止遍历：`room` 是本地快照，不知道 lwIP 的 `TCP_SND_QUEUELEN` 约束。
4. 对端 ACK → `tcp_sent` → `ack_tx_bytes_ += len` + `Pend(kWorkSent)` → 后台 `SentHandler` 一次性 `Ack`。
5. 池空 → `on_drain_`；还有剩余 → `Flush()` 继续推。

### 关闭与回收

- `Close()` 只是"开始关闭"：切状态、`Flush()`、试关一次。真正 `tcp_close` 由 `TryClose()` 三条件齐备时执行，否则靠后续 `tcp_sent` / `tcp_poll` 带来的扫描趟次重试。
- `Close()` 里那次 `TryClose()` 在 `PollHandler` 路径上一定失败（`events_ > 0`），是紧随其后的 `Finish()` 真正关掉的；保留它是为了让"调用者栈上就地关掉"这条常见路径不必等一个 poll 周期。
- `Shutdown()`（停服专用，私有）：`Close()` → `SendPool::Clear(this)` → `TryClose()`。多一步 `Clear` 是因为停服后没人再消费 `tcp_sent`，不主动清空发送链就永远卡在"链上还有 chunk"这一条前置上。
- `tcp_err` 路径特殊：lwIP 约定回调返回后 pcb 已失效，故就地 `pcb_ = nullptr`、`DropAll + PbufFree`、直落 `k_Closed`、寄存 `err_code_`、`Pend(kWorkError)`；`SendPool::Clear` 留给后台（`Finish` 会触发业务回调，不宜在 tcpip 线程做）。只有 `Pend` 失败时才就地清理并 `TryRelease` —— 漏清理会让 chunk 永久占池并持有已回收的 conn。
- `TryRelease()`：`on_release_` → `owner_ = nullptr` → `k_Recycled` → `DeferRecycle`（先 `DetachSlot` 清位）。下一个 `Allocate()` 的 `CommitRecycle()` 把它搬回 free 链。
- `~AsyncConnection` 是最后一道防线：清 `SendPool` → `LwipApiCall` 里 `DropAll + PbufFree + LwipRawClose` → `events_ != 0` 打 UAF 告警 → 清空回调 → 释放接收缓冲。

---

## 线程安全与调用约束

1. **禁止在 lwIP 回调里调 `LwipApiCall`**：`tcpip_api_call` 是同步等待，在 tcpip 线程自身调用必然死锁。跨线程动作一律 `Pend(bits)`，由扫描任务推进。
2. **`LwipRawClose` 只能在 tcpip 线程**；`~AsyncConnection` **绝不能**在 tcpip 或扫描任务里执行（它内部会 `LwipApiCall`，且扫描任务正持有该对象）。
3. **`Append` 的 no-copy 语义**：不带 `TCP_WRITE_FLAG_COPY` 时池里只有指针，`data` 必须保活到 `CompeleteCb` 触发。
4. **`CompeleteCb` 在锁外执行**：`Ack` / `Clear` 都是"锁内摘链 → 锁外 `Finish()`"，所以回调里可以再 `Append`（续发下一批就是这么写的）。但不要在回调里**析构**本连接——`Finish` 的调用栈还在这个连接的处理路径上，交给 `Close()` 走正常回收。
5. **`OnData` 的 `data` 只在回调期间有效**，需要留存必须拷贝。
6. **`events_` 不能绕过**：处理体前后必须 `IncPending/DecPending`。业务在回调里调 `Close()` 时 `TryClose` 会因 `events_ > 0` 早退 —— 这正是防止"在自己的栈上把自己回收掉"的闸门。新增任何后台入口都要遵守。
7. **调度失败要有兜底**：`Pend` 返回 `false` 说明没人会处理，`tcp_err` 路径就地清理；其余路径把位留着等下一轮 poll。
8. **复用对象要清场**：`Init()` 必须复位 `work_` / `ack_tx_bytes_` / `err_code_` / `events_` / `released_` / `ack_rx_bytes_` / `tx_head_` / `tx_tail_` / `tx_count_`，否则新连接一上来就被当成上一条的事件处理，甚至接着用上一条的发送链。
9. **`TakeWork` 的返回值必须与掩码相与**（见[扫描任务](#扫描任务与事件位)）。

---

## 配置项

### 组件 Kconfig（`menuconfig → MyAsyncTcp组件配置`）

| 宏 | 默认值 | 范围 | 含义 |
| --- | :-: | :-: | --- |
| `CONFIG_SERVER_BACKLOG_LEN` | 32 | — | `tcp_listen_with_backlog` 的等待队列长度 |
| `CONFIG_SEND_POOL_CHUNK` | 24 | 16 ~ 32 | 全局发送管理块上限（所有连接共享） |
| `CONFIG_CONNECTION_CLEAN_TIME` | 30 | — | 池收缩定时器周期（秒） |
| `CONFIG_CONNECTION_POOL_KEEP` | 1 | 0 ~ 16 | 每次收缩后保留的空闲对象数，其余析构还内存 |

### 源码内常量

| 常量 | 值 | 位置 | 含义 |
| :-: | :-: | :-: | --- |
| `CONFIG_ASYNC_POLL_TIME` | 1 | `src/AsyncConnection.cc` | `tcp_poll` 间隔指数（lwIP 粗定时器 500ms 单位），实测约 500ms |
| `AsyncServer::worker_name_` | `"Tcp<端口>"` | `include/AsyncServer.h` | 扫描任务名（构造时按端口生成，`End()` 按名字 Clear；名字必须唯一，否则会跨服务误清） |
| `AsyncServer::kScanMask` | 全部 6 个位 | `include/AsyncServer.h` | 扫描任务负责的位集合 |

### 相关的外部配置

| 宏 | 影响 |
| --- | --- |
| `CONFIG_LWIP_MAX_ACTIVE_TCP` | 同时存在的 pcb 上限（默认 16），决定并发连接天花板 |
| `CONFIG_MAX_BACKGROUND_TASKS` | 后台队列深度（本工程 64），满了 `Schedule` 返回 `false` |
| `CONFIG_TCP_MSS` / `TCP_WND` | 决定单连接吞吐与 `tcp_sndbuf` 窗口大小 |

---

## 已知限制与注意事项

- **客户端已补（1.6.0 起 TCP，1.7.0 起可接 TLS）**：`AsyncClient` 负责 `tcp_connect` 与生命周期，成功后交出 `net::ITransport`；TLS 通过 `SetStage`（`net::StageFn`）挂在建链与交付之间，实现方在 my-tls（`TlsClientStage`）。**没做**的是域名解析：`Connect()` 只接受 `ip_addr_t` 或点分十进制字符串，要按域名连得自己在 `my-asyncdns` 解析完再把地址喂进来。
- **客户端只有一条连接**：`ConnRegistry` 支持多条，但 `AsyncClient` 一次只维护一条（`Connect` 期间再调会被拒）。
- **扫描是全表遍历**：`ForEachLive` 走完本表所有段。`CONFIG_LWIP_MAX_ACTIVE_TCP = 16` 时这是上确界；连接数上千时单轮耗时线性增长，届时应改成"只遍历本轮有位的连接"。
- **扫描任务名已按端口隔离**（1.5.0 起）：`End()` 用 `bg.Clear("Tcp<port>")` 只清自己的扫描节点，多服务并存时互不干扰。早期版本用的是固定名 `"TcpWorker"`，停 A 会顺带清掉 B 排队中的那一棒。
- **`End()` 第 2 步的等待是"节点析构"而不是"标记交还"**：节点要析构时 `DropTcpScan` 才减 `scan_nodes_`；只看 `scan_running_` 会在任务收尾的"先撒手、再复查抢回"窗口里提前放行，随后 `registry_` 被释放就是 UAF。`MyBackground::Clear` 现在会把 `cancelled` 打在正在执行的那一棒上，所以这个等待只覆盖"当前这一棒跑完"（≤1 趟），不再需要循环补清；超时（500ms）只剩"后台线程被别的任务长期占满"这一种成因，超时会打 `ESP_LOGW`。
- **`WaitDrained` 超时分支只认 `alive_`**：`waited >= timeout` 时返回 `alive_ == 0`，不再检查 `Scanning()`。正常时序下扫描任务已在 `End()` 第 2 步被清，但若扫描恰好正在跑，这里可能提前返回 `true`。
- **发送池全局共享**：单条连接连续 `Append` 可能占满 24 个 chunk，饿死其他连接；`PollHandler` 的兜底正是为打破这种僵死而设计。`SendPool::Append` 失败时**不打日志**，业务必须检查返回值，否则响应会静默丢失。
- **池满没有"强制 Flush 后重试"策略**：当前直接返回 `false`（见待办）。
- **对端不回 ACK 时**：`Close()` 后连接停在 `k_HalfClosedLocal`，靠 lwIP 重传耗尽触发 `tcp_err` 收尾，不会立刻释放。
- **`last_rx_ms_` 非原子**：只在缓冲区由空转非空时更新，只用于粗粒度超时判定。
- **诊断接口只有 `GetRemotePort()` / `GetRemoteIp()`**：`GetConnectionState` / `GetMSS` / `GetLocalIp` 等已随接口精简删除；库内状态是 `ConnectionState`，与 lwIP 的 `tcp_state` 不是同一套枚举。
  `GetRemoteIp()` 返回**网络字节序**，直接打印需要 `IP2STR` 或 `ntohl`。
- **TLS 相关状态预留未实现**：`k_TlsHandshaking` / `k_TlsClosing` 只在 `CanFlush()` 里放行，当前版本仅覆盖明文 TCP。
- **段不回收**：`ConnSeg` 一经分配就留在表里（槽可复用），直到 `ConnRegistry::Release()` 整链释放。
- **`ConnPool` 单例故意泄漏**：不提供进程级析构，芯片复位即回收。

---

## ToDo

1. 发送池满时增加可配置策略：先对目标连接 `Flush()` 腾出空间再尝试入池，减少静默失败。
2. 扫描改为"只遍历本轮有位的连接"（按段汇总位图），摆脱全表遍历。
3. 多服务共存的扫描任务名隔离（每实例一个名字），消除 `Clear` 的越界影响。

- 问题
  1. 池满静默返回false,无背压查询：业务侧写不出“把窗口填满”的循环，加Space()
  2. HasChunk是全局线性扫描：被PollHandler/SetHandler/TryClos高频调用，加1个conn级原子chunk计数即可O(1)
  3. Flush在lwip线程持有sendpool全局锁遍历全表：Chunk挂在连接上
  4. Ack先foreach再erase_if两次加锁
  5. rx_timeout_second/last_rx_ms非原子跨线程读写
  6. RecvHandler的if（conn->on_data_依赖一个隐式前提：OnData中添加if(cb) Pend(kWorkRecv)
  7. tcp_recved只在下一次补
  8. pollHandler每tick对每条已建立连接调一次on_drain_

---

## FAQ

**Q：上层会话应该拿 `AsyncConnection*` 还是 `net::ITransport*`？**
A：拿 `ITransport*`。`AsyncConnection` 是全功能对象（能查状态、能碰 pcb），只适合 `AsyncServer` 的业务回调这一层；再往上（HTTP / WS 会话）一律用 `net::WrapConnection(conn)` 换成语义更窄的字节流。这样同一套会话代码能跑在 TLS 上（那边是 `net::WrapTls`），也不用 include `lwip/tcp.h`。

**Q：`Append` 返回 `true`，但对端没收到数据？**
A：`Append` 只入池。不带 `COPY` 时必须自己 `Flush()`；带了 `COPY` 但窗口满时数据留在池里，会在下一次 `tcp_sent` 或 `tcp_poll` 时自动推进。

**Q：`Append` 返回 `false` 怎么排查？**
A：三种可能：状态已不在 `CanAppend()`（正在关闭）、`data/len` 非法、发送池满（`CONFIG_SEND_POOL_CHUNK`）。池满是全局的，先确认是否有单条连接在狂发。

**Q：`OnDrain` 和 `CompeleteCb` 有什么区别？**
A：`CompeleteCb` 是**单个 Chunk** 被完全 ACK 时触发（在 `~Chunk` 里，锁内）；`OnDrain` 是**本连接在池中的 chunk 全部排空**时触发，适合"一批响应发完"的语义。

**Q：连接什么时候才能真正被复用？**
A：`k_Closed` 且 `events_ == 0` → `TryRelease()` → `on_release_` → `k_Recycled` → defer 链；下一个 `Allocate()` 的 `CommitRecycle()` 把它搬进 free 链。`Init()` 会复位全部状态与回调。

**Q：连接"卡住"不再收发怎么办？**
A：先看发送池是否被占满、业务是否处理了 `Append` 的返回值；再看状态是否已进半关闭。正常情况下 `PollHandler` 每个 poll 周期会 `Flush()` 或补 `OnDrain`，可自愈。

**Q：`Close()` 之后还能收数据吗？**
A：能。`k_HalfClosedLocal` 仍允许接收并交付 `on_data_`，只是不能再 `Append`。对端 FIN 到达后进入 `k_Closing`。

**Q：`End()` 为什么要先 `bg.Clear()` 再关监听？**
A：顺序保证三件事：① 停服后不再产生新的扫描；② `WakeTcpHandler` 立即拒绝（`stopping_`）；③ `CloseAll` 之后没有 `tcp_sent` 消费者，所以 `Shutdown()` 必须自己清池。顺序错了就会在 `WaitDrained` 里白等 500ms。

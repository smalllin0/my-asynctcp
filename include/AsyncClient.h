#ifndef MY_ASYNC_CLIENT_H_
#define MY_ASYNC_CLIENT_H_

#include "lwip/err.h"
#include "lwip/ip_addr.h"    
#include "AsyncConnection.h" 
#include "ITransport.h"

#include <atomic>
#include <cstdint>

class ConnRegistry;

/// @brief 连接建立成功回调，交出字节流
/// @note 调用方负责 delete transport, 必须等它触发 ITransport::ClosedCallback 
///       之后才能 delete 适配器析构只摘回调，不关闭连接（见 ITransport.h）。
using ClientReadyCb = void (*)(void* ctx, net::ITransport* transport);

/// @brief 连接建立失败回调：SYN 被 RST、重传超时、被 abort 等
using ClientFailCb = void (*)(void* ctx, err_t err);


/// @brief 异步 TCP 客户端：发起一次连接，成功时交出 net::ITransport
///
/// 【明文与 TLS 的差异，在交付时机】
///   TCP 建链成功只说明 SYN 通了。TLS 还要再握一次手才有字节流，而且握手
///   是异步推进的，所以这里给了两条路：
///     - 明文（默认）：TCP 一通就 WrapConnection，直接交给 OnReady；
///     - TLS：SetStage 之后，TCP 一通只把 conn 交给第二阶段，由它握手完成
///       之后才调 ready。上层看到的 OnReady 永远是"字节流已经可用"，
///       握手失败以 OnFail 上报，不会先给一条假的 Ready。
///   见 net::StageSink / net::StageFn。
///
/// 【线程模型】
///   - Connect() 可在任意线程调用，内部切到 tcpip 线程建 pcb 并发 SYN；
///     它只负责"发起"，不阻塞等结果。
///   - OnReady / OnFail 一律在 MyBackground 后台线程上执行（与 AsyncServer
///     的 OnAccept 同一条线程），里面可以安全地再发数据、再连一条。
///
/// 【一次一条】
///   一个对象同时只维护一条连接：OnReady 交出 transport 之后，本对象就
///   不再持有它（只保留登记表）。要连第二条就再建一个 AsyncClient ——
///   这样连接名与扫描任务天然分开，不会互相 Clear。
///
/// 【生命周期】
///   `~AsyncClient()` 会 End()：关掉本对象名下所有连接并等它们归还。
///   End() 正常返回时，所有 transport 的 ClosedCallback 都已经跑完，
///   此时 delete transport 是安全的。所以顺序必须是：
///       1. 处理 transport（Close + delete，或等 ClosedCallback）
///       2. 再销毁 AsyncClient
class AsyncClient {
public:
    /// @brief 把 AsyncConnection 包装成字节流的钩子
    /// @note 默认 nullptr = net::WrapConnection（明文 TCP）。
    ///       只在**没有**设置第二阶段（SetStage）时才会被调用。
    /// @return 返回 nullptr 视为包装失败：连接会被立刻收掉，并走 OnFail(ERR_MEM)
    using TransportFn = net::ITransport* (*)(AsyncConnection* conn, void* ctx);

    AsyncClient();
    ~AsyncClient();

    AsyncClient(const AsyncClient&)            = delete;
    AsyncClient& operator=(const AsyncClient&) = delete;

    /// @brief 连接成功回调（必须在 Connect 之前设置）
    void OnReady(ClientReadyCb cb, void* ctx = nullptr) { on_ready_ = cb; on_ready_ctx_ = ctx; }
    /// @brief 建立阶段失败回调（可选）
    void OnFail(ClientFailCb cb, void* ctx = nullptr)   { on_fail_ = cb; on_fail_ctx_ = ctx; }
    /// @brief 设置 transport 包装方式，见 TransportFn
    void SetTransportFn(TransportFn fn, void* ctx = nullptr) { make_transport_ = fn; make_transport_ctx_ = ctx; }

    /// @brief 设置第二阶段：TCP 建链之后、交付之前再走一段（典型：TLS 握手）
    /// @param fn  见 net::StageFn。传 nullptr 恢复"建链即交付"的默认行为。
    /// @param ctx 交给 fn 的上下文，**必须比本对象活得久**
    ///            （my-tls 那边就是 TlsClientStage 实例）。
    /// @note 一次连接只走一次 fn；一个 Stage 实例同时只服务一条连接。
    /// @note 与 SetTransportFn 互斥：设了 stage 就不再调用 TransportFn。
    void SetStage(net::StageFn fn, void* ctx = nullptr) { stage_fn_  = fn; stage_ctx_ = ctx; }
    /// @brief 关闭 Nagle（必须在 Connect 之前调用）
    void SetNoDelay(bool on) { nodelay_ = on; }

    bool Connect(const ip_addr_t& addr, uint16_t port);
    bool Connect(const char* ip, uint16_t port);
    void Disconnect();
    void End();

    /// @brief 是否正在建立（SYN 已发、还没 OnReady / OnFail）
    bool IsConnecting() const { return connecting_.load(std::memory_order_acquire); }

    uint8_t AliveCount() const;

private:
    friend class AsyncConnection;

    /// @brief lwIP 连接建立回调（tcpip 线程）
    static err_t ConnectedCb(void* ctx, tcp_pcb* pcb, err_t err);
    /// @brief 连接就绪（后台线程）：在这里把 conn 包成 transport 交出去
    static void  OnConnected(void* arg, AsyncConnection* conn);
    /// @brief 连接错误（后台线程）
    static void  OnConnError(void* arg, err_t err);

    // ---- 第二阶段（net::StageSink）的三个口 ----
    /// @brief 取"交付 / 上报"权，见 net::StageSink::wanted
    static bool StageWanted(void* ctx);
    /// @brief 第二阶段成功：交付 transport
    static void StageReady(void* ctx, net::ITransport* t);
    /// @brief 第二阶段失败：收掉半成品连接并上报
    static void StageFailed(void* ctx, err_t err);

    static bool  TcpScanTask(void* arg);
    static void  DropTcpScan(void* arg);

    bool             WakeScanner();
    net::ITransport* MakeTransport(AsyncConnection* conn);
    /// @brief 取走"待交付/待上报"的状态。只有第一次成功
    /// @return false = 已经被 End/Disconnect/OnConnError 抢先处理过
    bool             TakePending();
    /// @brief 无条件上报建立阶段失败（调用方自己保证没报过）
    void             NotifyFail(err_t err);

    char                          worker_name_[12]{};   // "Cli<序号>"，全局唯一
    ConnRegistry*                 registry_{nullptr};
    std::atomic<AsyncConnection*> conn_{nullptr};       // 仅 connecting 期间有效
    ConnOwner                     owner_;
    std::atomic<bool>             stopping_{false};     // 停止中：不再扫描、不再接新活
    std::atomic<bool>             scan_running_{false};
    std::atomic<uint8_t>          scan_nodes_{0};
    std::atomic<bool>             connecting_{false};
    std::atomic<bool>             delivered_{false};    // 已交付过 transport（错误改由 ClosedCallback 告知）
    bool                          nodelay_{false};

    TransportFn   make_transport_{nullptr};  void* make_transport_ctx_{nullptr};
    net::StageFn  stage_fn_{nullptr};        void* stage_ctx_{nullptr};
    ClientReadyCb on_ready_{nullptr};        void* on_ready_ctx_{nullptr};
    ClientFailCb  on_fail_{nullptr};         void* on_fail_ctx_{nullptr};
};

#endif  // MY_ASYNC_CLIENT_H_

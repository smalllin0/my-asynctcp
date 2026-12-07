#ifndef ASYNCSERVER_H_
#define ASYNCSERVER_H_

#include "lwip/ip_addr.h"   // ip_addr_t 是值成员，需要完整定义
#include "my_background.h"
#include "AsyncConnection.h"

/// @brief 活连接登记表
class ConnRegistry;
struct tcp_pcb;




class AsyncServer {
public:
    struct AcceptTask;

    AsyncServer(ip_addr_t addr, uint16_t port);
    AsyncServer(uint16_t port) : AsyncServer(IPADDR4_INIT(0), port) {}
    ~AsyncServer();

    void Begin();
    void End();
    /// @brief 设置新连接默认是否采取延迟改善策略
    void SetNoDelay(bool nodelay) { nodelay_ = nodelay; }
    
    /// @brief 设置客户端连接成功时的回调函数及参数
    void OnAccept(ConnectCb handler, void* arg) { on_accept_ = handler; on_accept_arg_ = arg; }

private:
    friend class AsyncConnection;

    /// @brief 扫描任务负责的事件位
    static constexpr uint32_t kScanMask =
        kWorkRecv | kWorkSent | kWorkPoll | kWorkError | kWorkClose | kWorkConnected;

    static err_t AcceptCb(void* ctx, tcp_pcb* pcb, err_t err);



    bool WakeTcpHandler();

    static bool TcpScanTask(void* arg);
    static void DropTcpScan(void* arg);
    static void Finish(AsyncConnection* conn);
    /// @brief 是否还有连接欠着扫描位（遍历走过它之后才置上的那种）
    bool AnyPendingWork() const;

    /// @brief 事件的处理函数
    void RecvHandler(AsyncConnection* conn);
    void SentHandler(AsyncConnection* conn);
    void PollHandler(AsyncConnection* conn);
    void ErrorHandler (AsyncConnection* conn, uint32_t work);

    bool                nodelay_{false};
    uint16_t            port_;
    ip_addr_t           addr_;
    char                worker_name_[12]{};         // 后台任务名
    tcp_pcb*            pcb_{nullptr};

    ConnRegistry*           registry_{nullptr};     // 服务管理的连接注册表
    ConnOwner               owner_;                 // 连接所有者（负责处理连接产生的事件）
    std::atomic<bool>       stopping_{false};       // 服务正在停止（拒绝新连接、不再扫描）
    std::atomic<bool>       scan_running_{false};   // 工作进程正在排队 / 在跑
    std::atomic<uint8_t>    scan_nodes_{0};         // 当前扫描存在多少个任务节点（队中 + 正在跑）

    ConnectCb               on_accept_{nullptr};    void* on_accept_arg_{nullptr};
};

#endif
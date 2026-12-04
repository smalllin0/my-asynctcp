#ifndef ASYNCSERVER_H_
#define ASYNCSERVER_H_

#include "esp_netif.h"
#include "lwip/tcp.h"
#include "my_background.h"
#include "lwip/priv/tcpip_priv.h"
#include "AsyncConnection.h"

/// @brief 活连接登记表。定义在 src/ConnRegistry.h —— 公开头只需要知道
///        有这么一个类型，不必看见段链与位图的实现
class ConnRegistry;




class AsyncServer {
public:
    struct AcceptTask;

    AsyncServer(ip_addr_t addr, uint16_t port);
    AsyncServer(uint16_t port) : AsyncServer(IPADDR4_INIT(0), port) {}
    ~AsyncServer();

    void Begin();
    void End();
    /// @brief 设置新连接默认是否采取延迟改善策略
    void SetNoDelay(bool nodelay) {
        nodelay_ = nodelay;
    }
    
    /// @brief 设置客户端连接成功时的回调函数及参数
    void OnAccept(ConnectCb handler, void* arg) {
        on_accept_ = handler;
        on_accept_arg_ = arg;
    }

private:
    friend class AsyncConnection;

    /// @brief 扫描任务名
    static constexpr const char* kTcpWorkerName = "TcpWorker";

    /// @brief 扫描任务负责的事件位
    static constexpr uint32_t kScanMask =
        kWorkRecv | kWorkSent | kWorkPoll | kWorkError | kWorkClose | kWorkConnected;

    static err_t AcceptCb(void* ctx, tcp_pcb* pcb, err_t err);



    bool WakeTcpHandler();

    /// @brief 扫描任务：一趟遍历，把每条连接欠的活做完
    /// @return true = 还有活没做完（或遍历后又置了位），让 MyBackground 重排本节点；
    ///         false = 本轮完成，节点析构、scan_running_ 已交还
    static bool TcpScanTask(void* arg);
    static void DropTcpScan(void* arg);
    static void Finish(AsyncConnection* conn);
    /// @brief 是否还有连接欠着扫描位（遍历走过它之后才置上的那种）
    bool AnyPendingWork() const;

    /// @brief 各事件的处理函数
    void RecvHandler(AsyncConnection* conn);
    void SentHandler(AsyncConnection* conn);
    void PollHandler(AsyncConnection* conn);
    void ErrorHandler (AsyncConnection* conn, uint32_t work);

    bool            nodelay_{false};
    uint16_t        port_;
    ip_addr_t       addr_;
    tcp_pcb*        pcb_{nullptr};

    ConnRegistry*       registry_{nullptr};     // 服务管理的连接注册表
    ConnOwner           owner_;                 // 连接所有者（负责处理连接产生的事件）
    std::atomic<bool>   stopping_{false};       // 服务正在停止（拒绝新连接、不再扫描）
    std::atomic<bool>   scan_running_{false};   // 工作进程正在排队 / 在跑
    /// @brief 当前存在几个扫描节点（排队中 + 正在跑）
    /// @note 需要它才能安全地"交还标记"：收尾时任务会先 store(false) 再复查抢回，
    ///       这段窗口里 WakeTcpHandler 可能已经排了新的一棒 —— 此时旧节点析构时
    ///       若无条件清 scan_running_，就会把新节点持有的标记抹掉，新节点便在
    ///       "无人持有"的状态下扫描，End() 的等待会提前放行 → registry_ 被释放后 UAF。
    ///       由 DropTcpScan 只在计数归零时交还，就不会误伤新节点。
    std::atomic<uint32_t> scan_nodes_{0};

    ConnectCb           on_accept_{nullptr};    void* on_accept_arg_{nullptr};
};

#endif
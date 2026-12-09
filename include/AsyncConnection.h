#ifndef MY_ASYNC_CONNECTION_H_
#define MY_ASYNC_CONNECTION_H_

#include "lwip/err.h"   
#include "my_background.h"
#include <atomic>
#include <cstddef>
#include <cstdint>

class AsyncServer;
class AsyncConnection;
class AsyncClient;
class ConnRegistry;
class SendPool;
struct ConnPump;
struct RxBufferLink;
struct ConnSeg;
struct Chunk;
struct tcp_pcb;     // 只以指针持有，无需完整定义
struct pbuf;        // 同上（接收事件参数）


/// @brief 连接生命周期
/// @note 会话视角，不含 listen
enum class ConnectionState : uint8_t {
    // 构造 / 初始化
    k_Idle,               // 对象创建，无 PCB，未 Init
    k_Initialized,        // PCB 已分配，回调已挂

    // 连接建立
    k_DnsResolving,       // 【客户端】DNS 解析中
    k_TcpConnecting,      // 【客户端】SYN 已发，等 SYN-ACK
    k_TlsHandshaking,     // TLS 握手中

    // 可用
    k_Established,        // TCP/TLS 就绪，可收发

    // 半关闭
    k_HalfClosedRemote,   // 收到对端 FIN，本端仍可发送（CLOSE_WAIT）
    k_HalfClosedLocal,    // 本端不再写入数据，即将已有缓冲区后发送 FIN，仍可接收（FIN_WAIT_1/2）

    // 关闭
    k_TlsClosing,         // 【可选】TLS close_notify 交互中
    k_Closing,            // 正在关闭（事件events_归零、发送队列处理完毕）
    k_Closed,             // 底层已断开，等 events_ 清零

    // 回收
    k_Recycled,           // 归还池，等待复用
};

/// @brief 连接在槽位表里的位置
/// @note 一经分配不再变化（除非对象被销毁）
struct ConnSlot {
    ConnSeg* seg{nullptr};   // 所属段
    uint8_t  idx{0};         // 段内槽号
    bool     Valid() const { return seg != nullptr; }
};


/// @brief 连接持有归属（服务）接口
struct ConnOwner {
    bool (*wake_handler)(void* ctx){nullptr};   // 连接自己的唤醒函数
    void* ctx{nullptr};                         // 唤醒函数的上下文

    /// @brief 连接待办唤醒
    bool Wake() const { return wake_handler && wake_handler(ctx); }
};


/// @brief 接收数据交付方式
enum class RxMode_t : uint8_t {
    kPush = 0,          // 推送：RunRecv 把整条 pbuf 链交给 on_data_
    kPull,              // 拉取：只入缓冲，由持有者用 Read()/Peek() 按长度取（适配 TLS/BIO）
};

/// @brief 连接待办指示位
enum WorkBit : uint32_t {
    kWorkRecv      = 1u << 0,   // 接收链上有数据 / 拉取模式的门铃
    kWorkSent      = 1u << 1,   // tcp_sent：对端确认了若干字节
    kWorkPoll      = 1u << 2,   // tcp_poll 到点
    kWorkError     = 1u << 3,   // pcb 已失效（RST / abort）
    kWorkClose     = 1u << 4,   // 收到了 FIN，需要推进一步关闭
    kWorkConnected = 1u << 5,   // 主动连接成功（客户端路径）
};


/// @brief 数据接收回调
using DataCb        = void (*)(void* arg, void* data, size_t len);
/// @brief 连接轮询回调
using PollCb        = void (*)(void* arg);
/// @brief 连接成功回调
using ConnectCb     = void (*)(void* arg, AsyncConnection* c);
/// @brief 连接错误回调
using ErrorCb       = void (*)(void* arg, err_t error);
/// @brief 连接关闭回调
using ReleaseCb     = void (*)(void* arg);
/// @brief 发送队列排空回调
using DrainCb       = void (*)(void* arg);
/// @brief 拉取模式的数据到达唤醒回调
using RxWakeCb      = void (*)(void* arg);
/// @brief 发送完成回调（Append 的参数）
using CompeleteCb     = void (*)(void* ctx, size_t sent);

// ============================================================
// AsyncConnection
// ============================================================
class AsyncConnection {
public:
    AsyncConnection();
    ~AsyncConnection();

    
    void    Close();
    bool    Append(const void* data, size_t len, uint8_t apiflags,
                   CompeleteCb cb = nullptr, void* ctx = nullptr);
    size_t  Flush();

    uint16_t  GetRemotePort();
    uint32_t  GetRemoteIp() const;
    void SetRxTimeout(uint16_t second) { rx_timeout_second_ = second; }
    /// @brief 业务声明"我还在写"：置 true 后 TryClose 推迟到业务收尾
    /// @note 分块发送两块之间发送池恰好是空的，仅凭"池空"判断会切断后续块。
    void SetTxActive(bool active) { tx_active_.store(active, std::memory_order_release); }
    bool TxActive() const { return tx_active_.load(std::memory_order_acquire); }

    /// @brief 上一次 Append 因**全局发送池满**而失败（饥饿）
    /// @note 这种连接自己池子里一块都没有，所以永远不会收到 tcp_sent →
    ///       on_drain_，只能靠 500ms 的轮询兜底, 标记之后由扫描线程
    ///       在别人释放出块时补一次驱动。
    void MarkStarved() { tx_starved_.store(true, std::memory_order_release); }
    bool TxStarved() const { return tx_starved_.load(std::memory_order_acquire); }
    bool TakeStarved() { return tx_starved_.exchange(false, std::memory_order_acq_rel); }
    void SetNoDelay(bool nodelay);
    void OnError(ErrorCb cb, void* arg = nullptr)     { on_error_   = cb; on_error_arg_   = arg; }
    void OnData(DataCb cb, void* arg = nullptr)       { on_data_    = cb; on_data_arg_    = arg; }
    void OnPoll(PollCb cb, void* arg = nullptr)       { on_poll_    = cb; on_poll_arg_    = arg; }
    void OnRelease(ReleaseCb cb, void* arg)           { on_release_ = cb; on_release_arg_ = arg; }
    void OnDrain(DrainCb cb, void* arg = nullptr)     { on_drain_   = cb; on_drain_arg_   = arg; }
    void OnRxWake(RxWakeCb cb, void* arg = nullptr)   { on_rx_wake_ = cb; on_rx_wake_arg_ = arg; }

    

    /// @brief 设置接收交付方式
    /// @note 约定在连接建立后、数据流开始前设置一次；
    ///       切成 kPull 会立刻补一次唤醒，把之前已缓冲的字节交给持有者。
    void SetRxMode(RxMode_t mode);

    size_t Peek(void* dst, size_t len) const;
    size_t Read(void* dst, size_t len);
    size_t FlushAck();


    /// @brief 置待办位并唤醒负责它的扫描任务
    bool     Pend(uint32_t bits);

    /// @brief 读当前待办位（只看，不摘）
    uint32_t Work() const noexcept {
        return work_.load(std::memory_order_acquire);
    }

    /// @brief 原子摘走属于本类扫描的位，返回摘之前的值
    /// @note 返回值和 mask 相与才是本次拿到的位
    uint32_t TakeWork(uint32_t mask) noexcept {
        return work_.fetch_and(~mask, std::memory_order_acq_rel);
    }

private:
    friend class AsyncServer;
    friend class AsyncClient;      // 客户端持有者：Init + 挂 on_connect_/on_error_
    friend struct ConnPump;        // 服务端 / 客户端共用的事件分派与扫描
    friend class ConnPool;
    friend class ConnRegistry;
    friend class SendPool;      


    void Init(tcp_pcb* pcb, ConnRegistry* registry, const ConnOwner* owner);
    void Shutdown();
    void DetachSlot() noexcept;
    void ReleaseSlot() noexcept;

    void IncPending();
    void DecPending();
    void TryClose();
    void TryRelease();
    bool CanAppend();
    bool CanFlush();
    void TransitionTo(ConnectionState new_state) noexcept;
    void HandleReceiveEvent(pbuf* pb);
    void HandlePollEvent();
    void HandleSentEvent(uint16_t len);

    AsyncConnection*                next_{nullptr};


    Chunk*                          tx_head_{nullptr};          // 链头
    Chunk*                          tx_tail_{nullptr};          // 链尾
    std::atomic<uint16_t>           tx_count_{0};               // 链上块数（无锁读，给 HasChunk 用）

    struct RxBufferLink*            buffer_link_{nullptr};      // 接收数据缓冲链
    ConnSlot                        slot_;                      // 连接所在槽信息
    ConnRegistry*                   registry_{nullptr};         // 活跃连接注册表
    const ConnOwner*                owner_{nullptr};            // 连接所属的所有者

    tcp_pcb*                        pcb_{nullptr};
    std::atomic<size_t>             events_{0};                 // 是否还需要这个，连接与任务已经解偶
    std::atomic<uint32_t>           work_{0};                   // 待办位（见 WorkBit）
    std::atomic<size_t>             ack_rx_bytes_{0};           // 已经接收完成字节数
    std::atomic<size_t>             ack_tx_bytes_{0};           // tcp_sent 累计确认字节
    std::atomic<bool>               tx_active_{false};          // 业务仍在写，关闭要等它收尾
    std::atomic<bool>               close_pending_{false};      // 收过"该关了"，等业务收尾后补状态迁移
    std::atomic<bool>               tx_starved_{false};         // Append 曾因全局池满失败，等补驱动
    uint32_t                        last_rx_ms_;
    uint16_t                        rx_timeout_second_{0};
    std::atomic<RxMode_t>           rx_mode_;                   // 接收交付方式
    bool                            nodelay_{false};
    std::atomic<err_t>              err_code_{ERR_OK};          // tcp_err 记下的错误码
    std::atomic<bool>               released_{false};           // 已归还池（保证只归还一次）
    std::atomic<ConnectionState>    state_{ConnectionState::k_Idle};

    ConnectCb       on_connect_{nullptr};       void* on_connect_arg_{nullptr};
    ErrorCb         on_error_{nullptr};         void* on_error_arg_{nullptr};
    DataCb          on_data_{nullptr};          void* on_data_arg_{nullptr};
    PollCb          on_poll_{nullptr};          void* on_poll_arg_{nullptr};
    ReleaseCb       on_release_{nullptr};       void* on_release_arg_{nullptr};
    DrainCb         on_drain_{nullptr};         void* on_drain_arg_{nullptr};
    RxWakeCb        on_rx_wake_{nullptr};       void* on_rx_wake_arg_{nullptr};
};

#endif  // MY_ASYNC_CONNECTION_H_
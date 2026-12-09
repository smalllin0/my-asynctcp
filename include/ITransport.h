#ifndef NET_ITRANSPORT_H_
#define NET_ITRANSPORT_H_


#include <cstddef>
#include <cstdint>

class AsyncConnection;




namespace net {

    /// @brief 数据追加标志
    /// @note **取值与 lwIP 的 TCP_WRITE_FLAG_* 一致**，可以原样透传给 tcp_write。
    ///       这两个位是同一条契约的两半，决定"要不要当场推"：
    ///         - 只有 kWriteCopy        → 底层拷一份后**立刻 Flush**（自动推）。
    ///           语义是"我就这一份，交给你了，推吧"；调用方返回后可以立刻复用/析构
    ///           源缓冲，不必再自己 Flush。
    ///         - 带 kWriteMore（可同时带 copy）→ **不自动 Flush**。
    ///           "后面还有，先攒着"优先级高于 copy：分片发送（WebSocket 帧、
    ///           多段响应体）靠它把整批塞进队列后统一 tcp_output 一次，
    ///           每片都推会把攒批彻底废掉。这一路必须由调用方显式 Flush()。
    enum AppendFlag : uint8_t {
        kWriteCopy = 0x01,      // 让底层拷贝一份（= TCP_WRITE_FLAG_COPY）
        kWriteMore = 0x02,      // 后面还有数据，先不要急着推（= TCP_WRITE_FLAG_MORE）
    };

    /// @brief 一次 Append 的数据已被底层完全接管（不等于对端已收到）
    using AppendDone = void (*)(void* ctx, size_t sent);
    /// @brief 收到字节流
    using DataFn     = void (*)(void* ctx, const uint8_t* data, size_t len);
    /// @brief 发送队列排空（可以继续发下一块）
    using DrainFn    = void (*)(void* ctx);
    /// @brief 底层连接已回收（此后不得再使用本对象）
    using ClosedFn   = void (*)(void* ctx);


    /// @brief 字节流抽象
    class ITransport {
    public:
        virtual ~ITransport() = default;

        /// @brief 追加数据到发送队列
        /// @param src 数据源
        /// @param len 数据大小
        /// @param flags 追加标志，见 AppendFlag
        /// @param cb 发送完成回调
        /// @param ctx 回调上下文
        /// @return 是否追加成功
        /// @warn 追加成功不是发送成功
        /// @note 自动 Flush 的只有一份数据：**带 copy 且不带 more** 时底层会
        ///       当场 Flush，等价于"Append + Flush"。带 more 的一律要自己 Flush。
        ///       不依赖这个捷径的实现（TLS 适配器自己攒裸记录）按各自文档走。
        virtual bool   Append(const void* src, size_t len, uint8_t flags = 0,
                            AppendDone cb = nullptr, void* ctx = nullptr) = 0;
        /// @brief 将发送队列冲刷到 Lwip 中，返回实际发送字节数
        virtual size_t Flush() = 0;

        /// @brief 开始关闭连接：本端不再发送，但连接还在，仍可接收对端数据
        /// @note 有延迟性 —— 只启动流程，不立即断开。Close 之后 Append 一律返回
        ///       false（CanAppend 只认 Established / HalfClosedRemote）；真正回收要等
        ///       发送池空且 events 归零，那时才触发 ClosedCallback。两者之间有窗口。
        virtual void   Close() = 0;

        /// @brief 告知传输层"业务还会继续写"，关闭要等业务收尾
        /// @note 对端先 FIN 时本端仍可发送（CLOSE_WAIT），传输层
        ///       不能收到 FIN 就 tcp_close —— 那会把还没入队的响应体截断。
        ///       但只靠"发送池为空"判断又不行：分块发送是一块一块入队的，两块
        ///       之间池子恰好是空的，此时关闭会截断后续块。
        ///       所以由业务层显式声明"我还在写"：置 true 后 TryClose 一律推迟，
        ///       收尾时置 false，连接随即完成关闭并回收（会话槽也在那一刻归还）。
        /// @note 默认空实现：不关心这个语义的传输（测试桩/纯客户端）无需改动。
        virtual void SetTxActive(bool active) { (void)active; }

        /// @brief 设置"接收空闲超时"（秒）
        /// @note 重复调用：不累加、不重启计时器。
        /// @note TLS 实现把计时挂在底层 TCP 上，语义为"密文多久不到"而非"明文多久
        ///       不到"。对端发一个只到一半的超长 record 时，本超时不会触发。
        /// @warning 暂无"超时"专用回调。上层只会收到 ClosedCallback，无法区分
        ///          "超时关闭"与"对端关闭"；需要区分就自己记最后一次收包时间。
        virtual void   SetRxTimeout(uint16_t seconds) = 0;

        // 回调注册：都允许传 nullptr 摘掉
        virtual void DataCallback(DataFn cb, void* ctx) = 0;
        virtual void DrainCallback(DrainFn cb, void* ctx) = 0;
        virtual void ClosedCallback(ClosedFn cb, void* ctx) = 0;

        /// @brief 连接是否为 TLS
        virtual bool     IsTls() const = 0;
        /// @brief 对端 IPv4（网络字节序，0 表示不可用）
        virtual uint32_t PeerIp() const = 0;
        virtual uint16_t PeerPort() const = 0;
    };

    /// @brief 从明文连接中获取以一条字节流抽象
    ITransport* WrapConnection(AsyncConnection* conn);

    // ------------------------------------------------------------
    // 第二阶段交付（配合 AsyncClient::SetStage）
    // ------------------------------------------------------------
    // 为什么需要它：TCP 建链成功 != 连接可用。TLS 客户端还要再握一次手，
    // 而握手是异步的（由后台线程按收包推进）。这时候若立刻交出一条"还要
    // 握手"的 ITransport，上层拿到的 OnReady 就是假的 —— 它写出去的第一块
    // 数据只能先压在记录层的明文队列里，而握手失败（证书不对、超时）又要
    // 等很久才以 ClosedCallback 的形式冒出来，上层分不清"连上了但被关"
    // 和"根本没连上"。
    //
    // 所以把"TCP 建链"到"字节流可用"之间留成一段可插拔的第二阶段：
    // AsyncClient 建链成功后不自己交付，而是把 conn 连同下面这三个口交给
    // StageFn，由它决定什么时候 ready、什么时候 failed。
    // ------------------------------------------------------------

    /// @brief 第二阶段的三个交付口，由 AsyncClient 填好后传进 StageFn
    struct StageSink {
        /// @brief AsyncClient 自己，回调时原样传回
        void* ctx{nullptr};

        /// @brief 还希望交付吗？
        /// @note **这一问会原子地取走交付权**（等价于 CAS 一次"建立中"），
        ///       因此同一时刻只有一条路径能拿到 true —— End()/Disconnect()
        ///       抢先之后就必然拿到 false。
        /// @note 拿到 false 时：不要再调 ready，自己把这条连接收掉
        ///       （TlsConnection 之类按自己的 auto_release 回收即可）。
        bool (*wanted)(void* ctx){nullptr};

        /// @brief 交付：交出字节流
        /// @pre 刚刚 wanted() 返回过 true（交付权在调用方手上）
        /// @note 交付之后连接的生命周期完全按 ITransport 约定走：
        ///       底层连接会替自己把 ClosedCallback 送到，别再碰 conn。
        void (*ready)(void* ctx, ITransport* t){nullptr};

        /// @brief 第二阶段失败
        /// @param err lwIP 的 err_t（负数错误码），这里用 int 收
        /// @note 只会生效一次（已被 End/Disconnect 撤掉的话直接忽略）。
        ///       连接由 AsyncClient 收尾，实现方不要自己去 close。
        void (*failed)(void* ctx, int err){nullptr};
    };

    /// @brief 第二阶段的入口
    /// @param ctx   AsyncClient::SetStage 时传进来的上下文
    /// @param conn  已经建链的裸连接（后台线程）
    /// @param sink  交付口
    /// @note 整段都在 my-asynctcp 的后台线程上跑，不需要另起任务；
    ///       耗时（比如等握手）应当让出而不是死等 —— 这个线程是所有连接共用的。
    using StageFn = void (*)(void* ctx, AsyncConnection* conn, const StageSink& sink);

}  // namespace net

#endif  // NET_ITRANSPORT_H_

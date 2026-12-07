#ifndef NET_ITRANSPORT_H_
#define NET_ITRANSPORT_H_


#include <cstddef>
#include <cstdint>

class AsyncConnection;




namespace net {

    /// @brief 数据追加标志
    enum AppendFlag : uint8_t {
        kWriteMore = 0x01,      // 后面还有数据，先不要急着推
        kWriteCopy = 0x02,      // 让底层拷贝一份，调用方可以立刻复用缓冲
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
        /// @param flags 追加标志
        /// @param cb 发送完成回调
        /// @param ctx 回调上下文
        /// @return 是否追加成功
        /// @warn 追加成功不是发送成功
        virtual bool   Append(const void* src, size_t len, uint8_t flags = 0,
                            AppendDone cb = nullptr, void* ctx = nullptr) = 0;
        /// @brief 将发送队列冲刷到 Lwip 中，返回实际发送字节数
        virtual size_t Flush() = 0;

        /// @brief 开始关闭连接：本端不再发送，但连接还在，仍可接收对端数据
        /// @note 有延迟性 —— 只启动流程，不立即断开。Close 之后 Append 一律返回
        ///       false（CanAppend 只认 Established / HalfClosedRemote）；真正回收要等
        ///       发送池空且 events 归零，那时才触发 ClosedCallback。两者之间有窗口。
        virtual void   Close() = 0;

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

}  // namespace net

#endif  // NET_ITRANSPORT_H_

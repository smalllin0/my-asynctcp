#ifndef NET_CONN_TRANSPORT_INTERNAL_H_
#define NET_CONN_TRANSPORT_INTERNAL_H_

#include <atomic>

#include "AsyncConnection.h"
#include "ITransport.h"

namespace net {

    /// @brief 明文 TCP 连接字节流抽像实现
    class ConnTransport final : public ITransport {
    public:
        explicit ConnTransport(AsyncConnection* conn);
        ~ConnTransport() override;

        bool   Append(const void* data, size_t len, uint8_t flags,
                    AppendDone cb, void* ctx) override;
        size_t Flush() override;
        void   Close() override;
        void   SetRxTimeout(uint16_t seconds) override;
        void   SetTxActive(bool active) override;

        void DataCallback(DataFn cb, void* ctx) override;
        void DrainCallback(DrainFn cb, void* ctx) override;
        void ClosedCallback(ClosedFn cb, void* ctx) override;

        bool     IsTls() const override { return false; }
        uint32_t PeerIp() const override;
        uint16_t PeerPort() const override;

        AsyncConnection* connection() const { return conn_.load(std::memory_order_acquire); }

    private:
        std::atomic<AsyncConnection*>   conn_{nullptr};           // 底层连接
        DataFn   data_{nullptr};   void* data_ctx_{nullptr};
        DrainFn  drain_{nullptr};  void* drain_ctx_{nullptr};
        ClosedFn closed_{nullptr}; void* closed_ctx_{nullptr};
    };

}  // namespace net

#endif  // NET_CONN_TRANSPORT_INTERNAL_H_

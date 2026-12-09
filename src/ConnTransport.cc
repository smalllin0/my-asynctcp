#include "ConnTransport.h"

namespace net {

    ConnTransport::ConnTransport(AsyncConnection* conn) : conn_(conn) 
    {
        if (!conn) return;
        conn->OnData([](void* self, void* data, size_t len) 
    {
            auto* t = static_cast<ConnTransport*>(self);
            if (t->data_) t->data_(t->data_ctx_, static_cast<const uint8_t*>(data), len);
        }, this);
        conn->OnDrain([](void* self) 
    {
            auto* t = static_cast<ConnTransport*>(self);
            if (t->drain_) t->drain_(t->drain_ctx_);
        }, this);
        conn->OnRelease([](void* self) 
    {
            auto* t = static_cast<ConnTransport*>(self);
            // 先断引用，再通知业务。
            //
            // TryRelease 的调用顺序是：on_release_(...) -> DeferRecycle(this)。
            // 也就是说这个回调一返回，AsyncConnection 就可能被下一条连接 Init
            // 复用。若此时还留着 conn_，本对象后续的 Append/Close 会写到别人的
            // 连接上，析构里的 OnData(nullptr) 会把别人的回调摘掉 —— 串台。
            //
            // 置空之后，本对象的所有方法都变成"安全但无效"（Append 返回 false），
            // 只剩析构这一个合法操作，和 ITransport::ClosedFn 的约定一致。
            t->conn_.store(nullptr, std::memory_order_release);
            if (t->closed_) t->closed_(t->closed_ctx_);
        }, this);
    }

    ConnTransport::~ConnTransport() 
    {
        // 用 exchange：ClosedCallback 已经走过的话 conn_ 为空，这里什么都不做
        AsyncConnection* c = conn_.exchange(nullptr, std::memory_order_acq_rel);
        if (!c) return;
        // 通知是唯一能进来的路径（连接没被回收就析构 = 调用方把包装扔掉但没关连接），
        // 这里把回调槽还回去，避免 AsyncConnection 留着指向已析构对象的 arg。
        c->OnData(nullptr, nullptr);
        c->OnDrain(nullptr, nullptr);
        c->OnRelease(nullptr, nullptr);
    }

    /// @brief 底层已回收时一律失败：与 ITransport::Close 之后"Append 必失败"同一语义
    bool ConnTransport::Append(const void* data, size_t len, uint8_t flags,
                            AppendDone cb, void* ctx) 
    {
        AsyncConnection* c = conn_.load(std::memory_order_acquire);
        return c && c->Append(data, len, flags, cb, ctx);
    }

    size_t ConnTransport::Flush() 
    {
        AsyncConnection* c = conn_.load(std::memory_order_acquire);
        return c ? c->Flush() : 0;
    }

    void ConnTransport::Close() 
    {
        AsyncConnection* c = conn_.load(std::memory_order_acquire);
        if (c) c->Close();
    }

    void ConnTransport::SetRxTimeout(uint16_t seconds) 
    {
        AsyncConnection* c = conn_.load(std::memory_order_acquire);
        if (c) c->SetRxTimeout(seconds);
    }

    void ConnTransport::SetTxActive(bool active) 
    {
        AsyncConnection* c = conn_.load(std::memory_order_acquire);
        if (c) c->SetTxActive(active);
    }

    void ConnTransport::DataCallback(DataFn cb, void* ctx) 
    {
        data_ = cb;
        data_ctx_ = ctx;
    }

    void ConnTransport::DrainCallback(DrainFn cb, void* ctx) 
    {
        drain_ = cb;
        drain_ctx_ = ctx;
    }

    void ConnTransport::ClosedCallback(ClosedFn cb, void* ctx) 
    {
        closed_ = cb;
        closed_ctx_ = ctx;
    }

    uint32_t ConnTransport::PeerIp() const 
    {
        AsyncConnection* c = conn_.load(std::memory_order_acquire);
        return c ? c->GetRemoteIp() : 0;
    }

    uint16_t ConnTransport::PeerPort() const 
    {
        AsyncConnection* c = conn_.load(std::memory_order_acquire);
        return c ? c->GetRemotePort() : 0;
    }

    ITransport* WrapConnection(AsyncConnection* conn) 
    {
        return new ConnTransport(conn);
    }

}  // namespace net

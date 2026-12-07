#include "ConnTransport.h"

namespace net {

    ConnTransport::ConnTransport(AsyncConnection* conn) : conn_(conn) 
    {
        if (!conn_) return;
        conn_->OnData([](void* self, void* data, size_t len) 
    {
            auto* t = static_cast<ConnTransport*>(self);
            if (t->data_) t->data_(t->data_ctx_, static_cast<const uint8_t*>(data), len);
        }, this);
        conn_->OnDrain([](void* self) 
    {
            auto* t = static_cast<ConnTransport*>(self);
            if (t->drain_) t->drain_(t->drain_ctx_);
        }, this);
        conn_->OnRelease([](void* self) 
    {
            auto* t = static_cast<ConnTransport*>(self);
            if (t->closed_) t->closed_(t->closed_ctx_);
        }, this);
    }

    ConnTransport::~ConnTransport() 
    {
        if (!conn_) return;
        conn_->OnData(nullptr, nullptr);
        conn_->OnDrain(nullptr, nullptr);
        conn_->OnRelease(nullptr, nullptr);
    }

    bool ConnTransport::Append(const void* data, size_t len, uint8_t flags,
                            AppendDone cb, void* ctx) 
    {
        return conn_ && conn_->Append(data, len, flags, cb, ctx);
    }

    size_t ConnTransport::Flush() 
    { return conn_ ? conn_->Flush() : 0; }

    void ConnTransport::Close() 
    {
        if (conn_) conn_->Close();
    }

    void ConnTransport::SetRxTimeout(uint16_t seconds) 
    {
        if (conn_) conn_->SetRxTimeout(seconds);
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
        return conn_ ? conn_->GetRemoteIp() : 0;
    }

    uint16_t ConnTransport::PeerPort() const 
    {
        return conn_ ? conn_->GetRemotePort() : 0;
    }

    ITransport* WrapConnection(AsyncConnection* conn) 
    {
        return new ConnTransport(conn);
    }

}  // namespace net

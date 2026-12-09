#ifndef MY_ASYNC_TCP_SEND_POOL_H_
#define MY_ASYNC_TCP_SEND_POOL_H_


#include <cstddef>
#include <cstdint>
#include <mutex>
#include "sdkconfig.h"
#include "esp_log.h"
#include "AsyncConnection.h"

class AsyncConnection;



/// @brief 发送管理块
/// @note 只记"发到哪了、被确认到哪了"，不持有数据
struct Chunk {
    AsyncConnection*    conn{nullptr};   // 关联的连接
    const void*         data{nullptr};   // 数据源
    size_t              len{0};          // 数据长度
    size_t              sent{0};         // 已交给 lwip 的长度
    void*               ctx{nullptr};    // 回调上下文
    CompeleteCb         cb{nullptr};     // 发送完成回调
    uint8_t             flag{0};         // 标记当前段是 no copy 还是 copy
    size_t              acked{0};        // 已确认长度
    Chunk*              next_{nullptr};  // 链指针：空闲链 或 某连接的发送链

    /// @brief 在空槽位上装载发送任务
    void Reset(AsyncConnection* c, const void* d, size_t l,
               void* x, CompeleteCb fn, uint8_t fl) noexcept
    {
        conn  = c;
        data  = d;
        len   = l;
        sent  = 0;
        ctx   = x;
        cb    = fn;
        flag  = fl;
        acked = 0;
        next_ = nullptr;
    }

    /// @brief 结算本块：触发完成回调并清空
    /// @pre 必须在 SendPool 的锁外调用 —— 回调里通常会再 Append，
    ///      持锁回调就是自己等自己（std::mutex 不可重入）。
    void Finish() noexcept
    {
        CompeleteCb fn = cb;
        void*       x  = ctx;
        size_t      a  = acked;

        conn  = nullptr;
        data  = nullptr;
        len   = 0;
        sent  = 0;
        ctx   = nullptr;
        cb    = nullptr;
        flag  = 0;
        acked = 0;
        next_ = nullptr;

        if (fn) fn(x, a);
    }
};


/// @brief 全局发送管理池（容量 CONFIG_SEND_POOL_CHUNK，所有连接共享）
class SendPool {
public:
    
    static SendPool& GetInstance(){
        static SendPool instance;
        return instance;
    }

    bool Append(AsyncConnection* conn, const void* data, size_t len, uint8_t flags, CompeleteCb cb = nullptr, void* ctx = nullptr);
    bool Ack(AsyncConnection* conn, size_t size);
    void Clear(AsyncConnection* conn);

    /// @brief 本连接是否还有未结算的发送块
    bool HasChunk(AsyncConnection* conn);

    /// @brief 按 FIFO 遍历本连接的发送链，fn 返回 false 提前终止
    /// @note 整个遍历在锁内，fn 必须 noexcept、快速、不重入本池。
    template<typename Fn>
    void ForEach(AsyncConnection* conn, Fn&& fn) {
        if (!conn) return;
        std::lock_guard<std::mutex> lock(mtx_);
        for (Chunk* ch = conn->tx_head_; ch; ch = ch->next_) {
            if (!fn(*ch)) break;
        }
    }

    /// @brief 空闲块数（诊断用）
    size_t FreeCount() const {
        std::lock_guard<std::mutex> lock(mtx_);
        size_t n = 0;
        for (Chunk* ch = free_; ch; ch = ch->next_) ++n;
        return n;
    }

    /// @brief 池里还有空闲块吗（饥饿连接补驱动前问一句）
    bool HasFree() const {
        std::lock_guard<std::mutex> lock(mtx_);
        return free_ != nullptr;
    }


private:
    
    SendPool() noexcept;
    ~SendPool();

    SendPool(SendPool&&) = delete;
    SendPool(const SendPool&) = delete;
    SendPool& operator=(SendPool&&) = delete;
    SendPool& operator=(const SendPool&) = delete;

    /// @brief 把一块压回空闲链（调用方须已持锁）
    void PushFreeLocked(Chunk* ch) noexcept {
        ch->next_ = free_;
        free_    = ch;
    }

    /// @brief 锁外结算整条链：逐块回调后压回空闲链
    void Recycle(Chunk* list) noexcept;

    mutable std::mutex mtx_;
    Chunk*             free_{nullptr};                       // 空闲链
    size_t             used_{0};                             // 已出借块数（诊断）
    Chunk              slots_[CONFIG_SEND_POOL_CHUNK];       // 全部槽位，构造后不再重建
};

#endif /* MY_ASYNC_TCP_SEND_POOL_H_ */

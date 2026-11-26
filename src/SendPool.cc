#include "SendPool.h"


/// @brief 构造：把全部槽位串成空闲链（0 → 1 → ... → N-1）
/// @note 槽位只在这里构造一次，之后靠 Reset / Finish 反复装载，不重建。
SendPool::SendPool() noexcept
{
    for (size_t i = CONFIG_SEND_POOL_CHUNK; i > 0; --i) {
        PushFreeLocked(&slots_[i - 1]);
    }
}

SendPool::~SendPool()
{
    if (used_) {
        ESP_LOGW("SendPool", "析构时仍有 %u 块未结算", (unsigned)used_);
    }
}

/// @brief 把数据添加到本连接的发送链尾
/// @param conn   目标连接
/// @param data   数据源（非 COPY 时需在完成回调前保持有效）
/// @param size   数据长度
/// @param flags  lwip 写入标志
/// @param cb     发送完成回调
/// @param ctx    回调上下文
/// @return true 表示已入链，不代表已经发出去
bool SendPool::Append(AsyncConnection* conn, const void* data, size_t size, uint8_t flags,
     CompeleteCb cb, void* ctx)
{
    if (!conn || !data || !size) return false;

    {
        std::lock_guard<std::mutex> lock(mtx_);

        Chunk* k = free_;
        if (!k) return false;               // 全局池满

        free_ = k->next_;
        k->Reset(conn, data, size, ctx, cb, flags);

        // 挂到本连接链尾（链头在连接上，所以这里要写连接对象）
        if (conn->tx_tail_) conn->tx_tail_->next_ = k;
        else                conn->tx_head_ = k;
        conn->tx_tail_ = k;

        conn->tx_count_.fetch_add(1, std::memory_order_release);
        ++used_;
    }

    return true;
}

/// @brief 确认本连接发送链上累计 size 字节
/// @return 存在被推进的发送任务时返回 true
/// @note 一趟走完本连接的链：边走边把整块确认完的摘下来串到待结算链，
///       出锁后统一 Finish —— 完成回调可能重入 Append，不能在锁内调。
bool SendPool::Ack(AsyncConnection* conn, size_t size)
{
    if (!conn || size == 0) return false;

    Chunk* done      = nullptr;     // 待结算链（保持 FIFO）
    Chunk* done_tail = nullptr;
    size_t done_cnt  = 0;
    bool   progressed = false;

    {
        std::lock_guard<std::mutex> lock(mtx_);

        Chunk* prev = nullptr;
        Chunk* k    = conn->tx_head_;

        while (k) {
            Chunk* next   = k->next_;
            size_t wanted = k->len - k->acked;

            // 预算用完了，后面的块留给下一次 tcp_sent
            if (wanted > 0 && size == 0) break;

            if (size < wanted) {
                // 部分确认：块留在链上，游标前移
                k->acked += size;
                progressed = true;
                break;
            }

            // 整块确认：摘链，串到待结算链尾
            size -= wanted;
            k->acked = k->len;
            progressed = true;

            if (prev) prev->next_ = next;
            else      conn->tx_head_ = next;
            if (conn->tx_tail_ == k) conn->tx_tail_ = prev;

            k->next_ = nullptr;
            if (done_tail) done_tail->next_ = k;
            else           done = k;
            done_tail = k;
            ++done_cnt;

            k = next;
        }

        if (done_cnt) {
            used_ -= done_cnt;
            conn->tx_count_.fetch_sub(static_cast<uint16_t>(done_cnt),
                                      std::memory_order_release);
        }
    }

    Recycle(done);      // 锁外结算
    return progressed;
}

/// @brief 清空指定连接的发送链（整条摘下，锁外逐块结算）
void SendPool::Clear(AsyncConnection* conn)
{
    if (!conn) return;

    Chunk* list = nullptr;
    {
        std::lock_guard<std::mutex> lock(mtx_);

        list = conn->tx_head_;
        if (!list) return;

        conn->tx_head_ = nullptr;
        conn->tx_tail_ = nullptr;
        conn->tx_count_.store(0, std::memory_order_release);

        size_t n = 0;
        for (Chunk* k = list; k; k = k->next_) ++n;
        used_ -= n;
    }

    Recycle(list);
}

/// @brief 本连接是否还有未结算的发送块
/// @note 读连接上的块计数，O(1)，不取锁 —— TryClose 与 PollHandler
///       每次收尾都会问，40 条连接下这是每秒几十次的全表扫描。
bool SendPool::HasChunk(AsyncConnection* conn)
{
    return conn && conn->tx_count_.load(std::memory_order_acquire) != 0;
}

/// @brief 锁外结算一条链：逐块回调、逐块压回空闲链
/// @note 顺序必须是"先 Finish 再压回"：Finish 会清 next_，
///       若先压回空闲链，Finish 会把空闲链截断。
void SendPool::Recycle(Chunk* list) noexcept
{
    while (list) {
        Chunk* next = list->next_;

        list->Finish();                     // 完成回调（业务层可能在这里再 Append）

        {
            std::lock_guard<std::mutex> lock(mtx_);
            PushFreeLocked(list);           // 此时 next_ 已为 nullptr
        }

        list = next;
    }
}

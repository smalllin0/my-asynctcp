#include "ConnPump.h"
#include "ConnRegistry.h"
#include "RxBuffer.h"       
#include "SendPool.h"
#include "lwip/pbuf.h"    
#include "my_sysInfo.h"
#include "esp_log.h"

#define TAG "ConnPump"


/// @brief 接收：交付数据，或对 kPull 持有者响门铃
void ConnPump::Recv(AsyncConnection* conn)
{
    // 拉取模式：仅唤醒业务层
    if (conn->rx_mode_.load(std::memory_order_acquire) == RxMode_t::kPull) {
        if (conn->buffer_link_->Size() > 0 && conn->on_rx_wake_) {
            conn->on_rx_wake_(conn->on_rx_wake_arg_);
        }
        return;
    }

    // 推送模式：整条 pbuf 链逐块交付业务层
    //
    // on_data_ 为空时不摘链：AcceptTask / OnConnected 里有"先交付、
    // 再 Pend(kWorkRecv)"的顺序，这中间到达的字节必须留在缓冲里，
    // 否则会静默丢掉第一包。
    struct pbuf* buffer = nullptr;
    size_t       total  = 0;
    if (conn->on_data_ && conn->buffer_link_->GetPbuf(buffer, total)) {
        for (auto* cur = buffer; cur; cur = cur->next) {
            conn->on_data_(conn->on_data_arg_, cur->payload, cur->len);
        }
        conn->ack_rx_bytes_.fetch_add(total, std::memory_order_acq_rel);
        conn->buffer_link_->PushBackToFree(buffer);
    }
}

/// @brief 发送确认：把累计 ACK 摊到发送块上，池空则通知业务层续发
void ConnPump::Sent(AsyncConnection* conn)
{
    // 位表示"有确认发生"，字节数在连接上累计。
    const size_t acked = conn->ack_tx_bytes_.exchange(0, std::memory_order_acq_rel);
    if (!acked) return;

    SendPool::GetInstance().Ack(conn, acked);

    // 池里还有块：先把能推进的推出去
    if (SendPool::GetInstance().HasChunk(conn)) conn->Flush();
    if (conn->on_drain_) conn->on_drain_(conn->on_drain_arg_);
}

/// @brief 轮询：接收超时 + 兜底重驱动 + 业务 on_poll
void ConnPump::Poll(AsyncConnection* conn)
{
    const uint32_t now = SystemInfo::GetMsSinceStart();

    if (conn->rx_timeout_second_ &&
        SystemInfo::Timeout(conn->last_rx_ms_, now,
                            conn->rx_timeout_second_ * 1000)) {
        // 兜底：对端已经不说话了，在途响应没人收，此时 TxActive 不能继续
        // 挡着关闭（否则业务侧收尾逻辑一旦漏掉 set(false)，这条连接就永不回收）
        conn->SetTxActive(false);
        conn->Close();
        ESP_LOGD(TAG, "接收超时，连接关闭。");
    }

    // 兜底推进
    if (conn->state_.load(std::memory_order_acquire) == ConnectionState::k_Established) {
        if (SendPool::GetInstance().HasChunk(conn)) {
            conn->Flush();
        } else if (conn->on_drain_) {
            conn->on_drain_(conn->on_drain_arg_);
        }
    }

    if (conn->on_poll_) {
        conn->on_poll_(conn->on_poll_arg_);
    }
}

/// @brief 错误 / 关闭 / 连接建立的处理体
/// @note kWorkClose 只把"该关了"翻译成 Close()：真正 tcp_close 由 TryClose
///       在发送池空、TxActive 为 false、events 归零后执行。
void ConnPump::Error(AsyncConnection* conn, uint32_t work)
{
    if (work & kWorkConnected) {
        conn->last_rx_ms_ = SystemInfo::GetMsSinceStart();
        conn->TransitionTo(ConnectionState::k_Established);
        if (conn->on_connect_) conn->on_connect_(conn->on_connect_arg_, conn);
    }

    // 对端 FIN 后推进本端关闭：以前这条路径要等 5s 接收超时，
    // 会话槽跟着白占 5s，是压测下池子很快满的直接原因之一。
    if (work & kWorkClose) conn->Close();

    if (!(work & kWorkError)) return;

    // SendPool 必须在后台清：Clear 会在锁外逐块触发业务完成回调
    SendPool::GetInstance().Clear(conn);

    if (conn->on_error_) {
        conn->on_error_(conn->on_error_arg_, conn->err_code_.load(std::memory_order_acquire));
    }
}

/// @brief 注册表里是否还有连接有事件要处理
bool ConnPump::AnyPending(const ConnRegistry* reg)
{
    bool has = false;
    reg->ForEachLive([&has](AsyncConnection* conn) {
        if (!has && (conn->Work() & kMask)) has = true;
    });
    return has;
}


/// @brief 扫描一趟：把每条连接欠的活一次性做完
/// @note 整趟持有宿主的 running 标记，所以同一时刻只有一个扫描节点。
///       重排期间新置的位由下一次遍历消化，不会被另排一棒抢着消费
///       （那也是重复扫描）。
bool ConnPump::ScanPass(ConnRegistry* reg, const std::atomic<bool>* stopping, std::atomic<bool>* running)
{
    if (!reg || !stopping || !running) return false;

    // 一旦停止，不再扫描
    if (stopping->load(std::memory_order_acquire)) return false;

    bool more = false;
    reg->ForEachLive([&more](AsyncConnection* conn) {
        // 1.1 当前连接没有任务要处理
        if (!(conn->Work() & kMask)) return;

        conn->IncPending();     // 进场：本轮内这条连接不会被回收

        // 1.2 建立任务处理（错误、关闭、连接建立）
        const uint32_t connected = conn->TakeWork(kWorkConnected) & kWorkConnected;
        if (connected) Error(conn, connected);

        // 2.2 接收任务处理
        if (conn->TakeWork(kWorkRecv) & kWorkRecv) Recv(conn);

        // 2.3 发：摊 ACK、续发，池空则通知 on_drain
        if (conn->TakeWork(kWorkSent) & kWorkSent) Sent(conn);

        // 2.4 先摘出终结位，处理放到最后 —— 轮询要靠它判断还该不该跑
        const uint32_t fatal = conn->TakeWork(kWorkError | kWorkClose) & (kWorkError | kWorkClose);

        // 2.5 轮询：接收超时、兜底重驱动、业务 on_poll
        const bool polled = (conn->TakeWork(kWorkPoll) & kWorkPoll) != 0;
        if (polled && !fatal) Poll(conn);

        // 2.6 错 / 关：终结性事件
        if (fatal) Error(conn, fatal);

        // 3. 前面的任务是否再次被发起
        if (conn->Work() & kMask) more = true;

        // 3.1 上次 Append 因全局发送池满而失败的连接：池一有富余就补一次驱动。
        if (conn->TxStarved() && SendPool::GetInstance().HasFree()) {
            conn->TakeStarved();
            if (conn->on_drain_) conn->on_drain_(conn->on_drain_arg_);
        }

        // 收尾：DecPending → TryClose → TryRelease
        conn->DecPending();
        conn->TryClose();
        conn->TryRelease();
    });

    // 遍历途中被停服：不重排，交给析构（Drop）交还标记
    if (stopping->load(std::memory_order_acquire)) {
        return false;
    }

    // 遍历期间又攒出了活：直接重排，标记不撒手
    if (more) return true;

    // 没有残留：先交还标记，再复查一次并抢回 —— 兜住"遍历走过某条连接之后
    // 才置上的位"。抢不回来说明别人已经排了新的一棒，交给它。
    running->store(false, std::memory_order_release);
    if (AnyPending(reg) &&
        !running->exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    return false;
}

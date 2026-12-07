#include "AsyncServer.h"
#include "ConnPump.h"
#include "ConnRegistry.h"
#include "SendPool.h"
#include "ConnPool.h"
#include "esp_log.h"
#include "lwip/tcp.h"
#include "LwipWrapper.h"
#include "RxBuffer.h"      
#include "my_sysInfo.h"     
#include <atomic>
#include <cstdio>
#include <new>

#define TAG "AsyncServer"

AsyncServer::AsyncServer(ip_addr_t addr, uint16_t port)
    : port_(port), addr_(addr)
{
    std::snprintf(worker_name_, sizeof(worker_name_), "Tcp%u", static_cast<unsigned>(port));

    owner_.ctx          = this;
    owner_.wake_handler = [](void* ctx) { return static_cast<AsyncServer*>(ctx)->WakeTcpHandler(); };
}

/// @brief 停服并释放登记表
/// @note End 只停服务、不销毁登记表（允许停完再 Begin）；
AsyncServer::~AsyncServer()
{
    End();
    delete registry_;
    registry_ = nullptr;
}

/// @brief 启动TCP服务器
void AsyncServer::Begin()
{

    if (pcb_) {
        ESP_LOGE(TAG, "服务启动：失败［ 服务已在运行 ]");
        return;
    }
    
    stopping_.store(false, std::memory_order_release);
    if (!on_accept_) {
        ESP_LOGE(TAG, "服务启动：失败［ 处理函数未设置 ]");
        return;
    }

    // 登记表跟随本对象：首次 Begin 建一次，之后 End / Begin 复用。
    if (!registry_) {
        registry_ = new (std::nothrow) ConnRegistry();
        if (!registry_) {
            ESP_LOGE(TAG, "服务启动：失败［ 登记表分配失败 ]");
            return;
        }
    }

    struct BeginMsg {
        AsyncServer* server;
        err_t        err;
    };

    BeginMsg msg = {this, ERR_OK};

    auto err = LwipApiCall(&msg, [](void* ctx) {
        auto* msg = reinterpret_cast<BeginMsg*>(ctx);
        auto* server = msg->server;
        auto& err = msg->err;
        
        auto* pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
        if (!pcb) {
            err = ERR_MEM;
            return;
        }

        // 绑定地址、端口
        err = tcp_bind(pcb, &(server->addr_), server->port_);
        if (err != ERR_OK) {
            tcp_abort(pcb);
            return;
        }

        // 监听连接
        auto* listen_pcb = tcp_listen_with_backlog(pcb, CONFIG_SERVER_BACKLOG_LEN);
        if (!listen_pcb) {
            tcp_abort(pcb);
            err = ERR_MEM;
            return;
        }
        server->pcb_ = listen_pcb;

        // 设置回调函数
        tcp_arg(listen_pcb, server);
        tcp_accept(listen_pcb,  &AsyncServer::AcceptCb);
    });

    if (err != ESP_OK || msg.err != ESP_OK) {
        ESP_LOGE(TAG, "服务启动：失败");
    } else {
        // 收缩节拍现在跟着全局池走（幂等，第一次取用也会自动拉起）
        ConnPool::GetInstance().StartReaper();
        ESP_LOGI(TAG, "服务启动：成功");
    }      
}

/// @brief 关闭服务器
void AsyncServer::End()
{
    if (!pcb_) return;

    // 1. 设置停止标识
    stopping_.store(true, std::memory_order_release);

    // 2. 停止排队中的扫描任务
    auto& bg = MyBackground::GetInstance();
    bg.Clear(worker_name_);
    if (!bg.OnBackgroundThread()) {
        // 等待正在运行的任务结束（防止End立即析构）
        int wait_ms = 0;
        while (scan_nodes_.load(std::memory_order_acquire) != 0) {
            if (++wait_ms > 500) {
                ESP_LOGW(TAG, "%s 等待扫描收尾超时，仍有 %u 未析构", worker_name_,
                         (unsigned)scan_nodes_.load(std::memory_order_relaxed));
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }
    scan_running_.store(false, std::memory_order_release);

    // 3. 停止监听
    LwipApiCall(this, [](void* ctx){
        auto* server = reinterpret_cast<AsyncServer*>(ctx);
        auto* pcb = server->pcb_;

        tcp_accept(pcb, nullptr);
        tcp_arg(pcb, nullptr);
        auto err = tcp_close(pcb);
        if (err != ERR_OK) {
            tcp_abort(pcb);
        }

        server->pcb_ = nullptr;
    });

    // 4. 关闭本服务连接，等待归池
    if (registry_) {
        registry_->CloseAll();
        if (!registry_->WaitDrained(500)) {
            ESP_LOGW(TAG, "停止时仍有 %u 条连接未归还，强制清理",
                     (unsigned)registry_->AliveCount());
        }
        registry_->Release();
    }
}

/// @brief 连接建立时任务
struct AsyncServer::AcceptTask : BgTask {
    struct Data {
        AsyncServer*        server;
        AsyncConnection*    conn;
        bool                delivered{false};   // "排上队但没来得及跑就被 Clear"才需要在这里代为关连接。
    };
    AcceptTask(AsyncServer* s, AsyncConnection* c) {
        emplace<Data>(s, c);
    }
    ~AcceptTask() override {
        auto* d = get<Data>();
        if (!d) return;
        auto* conn = d->conn;

        conn->DecPending();
        if (!d->delivered) {
            LwipApiCall(conn, [](void* ctx){
                auto* conn = reinterpret_cast<AsyncConnection*>(ctx);
                LwipRawClose(conn->pcb_);
            });
            conn->TransitionTo(ConnectionState::k_Closed);
            conn->TryRelease();
        }
    }
    protected:
    /// @return 恒为 false：accept 是单次交付，交付完就完成
    bool Run() override {
        auto* d = get<Data>();
        if (!d) return false;

        d->delivered = true;
        auto* server = d->server;
        auto* conn = d->conn;
        if (server->on_accept_) server->on_accept_(server->on_accept_arg_, conn);

        conn->Pend(kWorkRecv);
        return false;
    }
};

/// @brief 唤醒事件处理进程
bool AsyncServer::WakeTcpHandler()
{
    if (stopping_.load(std::memory_order_acquire)) return false;

    // 在队 or 在跑
    if (scan_running_.exchange(true, std::memory_order_acq_rel)) return true;

    // 先计数再排队：节点可能在 Schedule 返回前就被后台跑完并析构，
    // 计数必须提前加，否则那次析构会把计数减成负值
    scan_nodes_.fetch_add(1, std::memory_order_acq_rel);

    if (!MyBackground::GetInstance().Schedule(
        worker_name_,
        &AsyncServer::TcpScanTask,
        &AsyncServer::DropTcpScan,
        this)) 
    {
        scan_nodes_.fetch_sub(1, std::memory_order_acq_rel);
        scan_running_.store(false, std::memory_order_release);
        ESP_LOGE(TAG, "%s 调度失败", worker_name_);
        return false;
    }
    return true;
}

/// @brief 扫描任务：一趟遍历，把每条连接欠的活一次性做完
/// @return true = 本趟之后还有活，重排本节点；false = 完成，节点析构
/// @note 整趟都持有 scan_running_，所以同一时刻只有一个扫描节点。重排期间
///       新置的位由下一次遍历消化，不会被另排一棒抢着消费（那也是重复扫描）。
/// @note 分派顺序（建立 → 收 → 发 → 轮询 → 终结）只有 ConnPump 一处定义，
///       服务端与客户端共用，避免两边位序分叉。
bool AsyncServer::TcpScanTask(void* arg)
{
    auto* server = static_cast<AsyncServer*>(arg);
    if (!server) return false;
    return ConnPump::ScanPass(server->registry_, &server->stopping_, &server->scan_running_);
}

/// @brief 是否还有事件没有处理
bool AsyncServer::AnyPendingWork() const
{
    return ConnPump::AnyPending(registry_);
}

/// @brief 接收：交付数据，或对 kPull 持有者响门铃
/// @note 实现已挪到 ConnPump，与客户端共用；这里只保留调用点，
///       免得四个分派函数在两个宿主里各长一份。
void AsyncServer::RecvHandler(AsyncConnection* conn)
{
    ConnPump::Recv(conn);
}

/// @brief 发送确认：把累计 ACK 摊到发送块上，池空则通知业务层续发
void AsyncServer::SentHandler(AsyncConnection* conn)
{
    ConnPump::Sent(conn);
}

/// @brief 轮询：接收超时 + 兜底重驱动 + 业务 on_poll
void AsyncServer::PollHandler(AsyncConnection* conn)
{
    ConnPump::Poll(conn);
}

/// @brief 错误 / 关闭 / 连接建立的处理体
/// @note kWorkClose 没有正文：收尾的 TryClose 就是它的全部。
void AsyncServer::ErrorHandler(AsyncConnection* conn, uint32_t work)
{
    ConnPump::Error(conn, work);
}

/// @brief 扫描节点被销毁：最后一个节点消失时交还"已有一棒"的标记
/// @note 不能无条件清零。收尾时任务会先 store(false) 再复查抢回，这段窗口里
///       WakeTcpHandler 可能已经排了新的一棒 —— 清掉就把新节点持有的标记抹了。
///       按计数判断："我是不是最后一个"，是才撒手。
/// @note 节点退场必然"跑过"（重排的还会跑多轮），没有需要区分的执行状态；
///       标记是否该交还只看节点计数。
void AsyncServer::DropTcpScan(void* arg)
{
    auto* server = static_cast<AsyncServer*>(arg);
    if (!server) return;

    if (server->scan_nodes_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        server->scan_running_.store(false, std::memory_order_release);
    }
}

/// @brief 连接建立时回调函数（在Lwip中运行）
err_t AsyncServer::AcceptCb(void* ctx, tcp_pcb* pcb, err_t err)
{
    auto* server = reinterpret_cast<AsyncServer*>(ctx);
    if (!pcb) return ERR_ABRT;

    if (err != ERR_OK) {
        tcp_abort(pcb);
        return ERR_ABRT;
    }

    if (server->stopping_.load(std::memory_order_acquire)) {
        // 正在停服：监听 pcb 可能还没来得及关，这里直接拒掉
        tcp_abort(pcb);
        return ERR_ABRT;
    }

    // 从全局池取对象，登记进本服务器的表
    auto* conn = ConnPool::GetInstance().Allocate(*server->registry_);
    if (!conn) {
        ESP_LOGE(TAG, "获取连接对象失败.");
        tcp_abort(pcb);
        return ERR_ABRT;
    }
    conn->Init(pcb, server->registry_, &server->owner_);
    conn->SetNoDelay(server->nodelay_);
    conn->TransitionTo(ConnectionState::k_Established);
    conn->IncPending();
    auto ok = MyBackground::GetInstance().Schedule<AcceptTask>(
        "TcpAccept",
        server,
        conn
    );
    if (!ok) {
        ESP_LOGE(TAG, "连接创建任务调度失败.");
        auto& pcb = conn->pcb_;
        LwipRawClose(pcb);
        conn->TransitionTo(ConnectionState::k_Closed);
        conn->DecPending();
        ConnPool::GetInstance().DeferRecycle(conn);
        return ESP_FAIL;
    }

    return ERR_OK;
}

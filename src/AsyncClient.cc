#include "AsyncClient.h"
#include "ConnPump.h"
#include "ConnPool.h"
#include "ConnRegistry.h"
#include "LwipWrapper.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/tcp.h"
#include "my_background.h"
#include <cstdio>
#include <new>

#define TAG "AsyncClient"

/// @brief 连接名生成
namespace {
    std::atomic<uint32_t>   s_seq{0};
    constexpr uint32_t      kSeqMod = 1000000u;
}


AsyncClient::AsyncClient()
{
    std::snprintf(worker_name_, sizeof(worker_name_), "Cli%u", static_cast<unsigned>(s_seq.fetch_add(1, std::memory_order_relaxed) % kSeqMod));

    owner_.ctx          = this;
    owner_.wake_handler = [](void* ctx) { return static_cast<AsyncClient*>(ctx)->WakeScanner(); };
}

AsyncClient::~AsyncClient()
{
    End();
    delete registry_;
    registry_ = nullptr;
}

/// @brief 本表活连接数（正常情况下是 0 或 1，调试用）
uint8_t AsyncClient::AliveCount() const
{
    return registry_ ? static_cast<uint8_t>(registry_->AliveCount()) : 0;
}


/// @brief 发起连接（IPv4）。不阻塞。
/// @return false = 连"发起"都没成功（参数/内存/无路由），见日志；
///         true  = SYN 已发出，结果看 OnReady / OnFail
bool AsyncClient::Connect(const ip_addr_t& addr, uint16_t port)
{
    if (!IP_IS_V4_VAL(addr)) {
        ESP_LOGE(TAG, "只支持 IPv4 目标");
        return false;
    }
    if (connecting_.load(std::memory_order_acquire) ||
        conn_.load(std::memory_order_acquire) != nullptr) {
        ESP_LOGE(TAG, "已有连接在建立中，忽略本次请求");
        return false;
    }
    if (!on_ready_) {
        ESP_LOGE(TAG, "未设置 OnReady：连上之后无处交付，拒绝发起");
        return false;
    }
    if (!registry_) {
        registry_ = new (std::nothrow) ConnRegistry();
        if (!registry_) {
            ESP_LOGE(TAG, "登记表分配失败");
            return false;
        }
    }

    stopping_.store(false, std::memory_order_release);
    delivered_.store(false, std::memory_order_release);
    connecting_.store(true, std::memory_order_release);

    struct ConnMsg {
        AsyncClient* self;
        ip_addr_t    addr;
        uint16_t     port;
        err_t        err{ERR_OK};
    } msg{this, addr, port};

    const err_t api = LwipApiCall(&msg, [](void* ctx) {
        auto& m    = *static_cast<ConnMsg*>(ctx);
        auto* self = m.self;

        tcp_pcb* pcb = tcp_new_ip_type(IPADDR_TYPE_V4);
        if (!pcb) {
            m.err = ERR_MEM;
            return;
        }

        m.err = tcp_connect(pcb, &m.addr, m.port, &AsyncClient::ConnectedCb);
        if (m.err != ERR_OK) {
            tcp_abort(pcb);
            return;
        }

        auto* conn = ConnPool::GetInstance().Allocate(*self->registry_);
        if (!conn) {
            tcp_abort(pcb);
            m.err = ERR_MEM;
            return;
        }

        // Init 在 tcpip 线程内完成
        conn->Init(pcb, self->registry_, &self->owner_);
        conn->SetNoDelay(self->nodelay_);
        conn->TransitionTo(ConnectionState::k_TcpConnecting);

        conn->on_connect_     = &AsyncClient::OnConnected;
        conn->on_connect_arg_ = self;
        conn->on_error_       = &AsyncClient::OnConnError;
        conn->on_error_arg_   = self;

        self->conn_.store(conn, std::memory_order_release);
    });

    if (api != ERR_OK || msg.err != ERR_OK) {
        connecting_.store(false, std::memory_order_release);
        conn_.store(nullptr, std::memory_order_release);
        ESP_LOGE(TAG, "发起连接失败（err=%d%s）",  static_cast<int>(api != ERR_OK ? api : msg.err),
                 (api != ERR_OK ? "：tcpip 调用未完成" : ""));
        return false;
    }

    return true;
}

/// @brief 同上，地址用点分十进制字符串
bool AsyncClient::Connect(const char* ip, uint16_t port)
{
    ip_addr_t addr{};
    if (!ip || !ipaddr_aton(ip, &addr)) {
        ESP_LOGW(TAG, "地址解析失败：%s", ip ? ip : "(null)");
        return false;
    }
    return Connect(addr, port);
}

/// @brief 取消**尚未建立**的连接
/// @warn 已经交付出去的 transport 不归这里管，由调用方自己 Close
void AsyncClient::Disconnect()
{
    AsyncConnection* conn = conn_.exchange(nullptr, std::memory_order_acq_rel);
    const bool was_connecting = connecting_.exchange(false, std::memory_order_acq_rel);
    if (!conn) {
        if (was_connecting) ESP_LOGD(TAG, "取消连接：连接对象已交还，等它自己收尾");
        return;
    }
    // 只在"建立中"这一格非空。已交付出去的连接由调用方通过 transport 关。
    conn->Close();
}


// ============================================================
// lwIP 回调（tcpip 线程）
// ============================================================

/// @brief lwIP 连接建立回调（tcpip 线程）
err_t AsyncClient::ConnectedCb(void* ctx, tcp_pcb* /*pcb*/, err_t err)
{
    auto* conn = static_cast<AsyncConnection*>(ctx);
    if (!conn) return ERR_OK;

    if (err != ERR_OK) {
        // lwIP 在 SYN_SENT 收到 RST 时走的是 tcp_err，不走这里；
        // 所以这个分支理论上到不了，留着是为了"到得了也不会静默"。
        ESP_LOGE(TAG, "连接回调带错误 %d（非预期路径）", static_cast<int>(err));
        conn->pcb_ = nullptr;
        conn->err_code_.store(err, std::memory_order_release);
        conn->TransitionTo(ConnectionState::k_Closed);
        conn->Pend(kWorkError);
        return ERR_OK;
    }

    conn->Pend(kWorkConnected);
    return ERR_OK;
}

/// @brief 连接就绪（后台线程）：在这里把 conn 包成 transport 交出去
void AsyncClient::OnConnected(void* arg, AsyncConnection* conn)
{
    auto* self = static_cast<AsyncClient*>(arg);
    if (!self || !conn) return;

    // 停止中：End 已经开始，这时候再交出一条命不久矣的连接只会让调用方
    // 拿到一个立刻回调 Closed 的对象
    if (self->stopping_.load(std::memory_order_acquire)) {
        self->conn_.store(nullptr, std::memory_order_release);
        conn->Close();
        return;
    }

    // ---- 有第二阶段（TLS 握手）：交付时机交给它 ----
    // 注意这里**故意不清 conn_**：握手中途 Disconnect() / End() 还要靠它
    // 把这条半成品连接关掉。清空动作挪到 StageReady / StageFailed 里。
    if (self->stage_fn_) {
        const net::StageSink sink = {
            self, 
            &AsyncClient::StageWanted,
            &AsyncClient::StageReady, 
            &AsyncClient::StageFailed
        };
        self->stage_fn_(self->stage_ctx_, conn, sink);
        return;
    }

    // 明文：取交付权（Disconnect 抢先则放弃）
    if (!self->TakePending()) {
        self->conn_.store(nullptr, std::memory_order_release);
        conn->Close();
        return;
    }

    // 交出之后本对象不再引用它：连接的生命周期从此由登记表 + transport 决定
    self->conn_.store(nullptr, std::memory_order_release);

    net::ITransport* transport = self->MakeTransport(conn);
    if (!transport) {
        // 包装失败（TLS 槽位不足 / 分配失败）
        // 回收连接，按失败上报
        ESP_LOGE(TAG, "transport 包装失败，收掉连接");
        conn->Close();
        self->NotifyFail(ERR_MEM);
        return;
    }

    self->delivered_.store(true, std::memory_order_release);

    // 建立之前到达的字节还压在 buffer_link_ 里（Recv 里 on_data_ 为空时不摘链），
    // 这里补一次门铃把它们交给刚挂上的 transport。
    conn->Pend(kWorkRecv);

    if (self->on_ready_) self->on_ready_(self->on_ready_ctx_, transport);
}


// ============================================================
// 第二阶段（net::StageSink）
// ============================================================

/// @brief 取交付权：CAS 一次"建立中"，顺带挡住停止中的情形
/// @note 这一问就是 net::StageSink::wanted 的全部——它必须原子地"取走"
///       交付权，否则第二阶段两次 ready 就交了同一条连接两次。
bool AsyncClient::StageWanted(void* ctx)
{
    auto* self = static_cast<AsyncClient*>(ctx);
    return self && self->TakePending();
}

/// @brief 第二阶段成功：交付 transport
void AsyncClient::StageReady(void* ctx, net::ITransport* t)
{
    auto* self = static_cast<AsyncClient*>(ctx);
    if (!self || !t) return;

    // 交付权已在 StageWanted 里取走，这里只做交付
    self->conn_.store(nullptr, std::memory_order_release);
    self->delivered_.store(true, std::memory_order_release);

    // 这里不再补 Pend(kWorkRecv)：第二阶段（TLS）在建链时就把连接切成了
    // kPull，"建链 → 交付"之间到达的密文早以门铃形式喂给记录层了。
    if (self->on_ready_) self->on_ready_(self->on_ready_ctx_, t);
}

/// @brief 第二阶段失败：回收半成品连接并上报
void AsyncClient::StageFailed(void* ctx, int err)
{
    auto* self = static_cast<AsyncClient*>(ctx);
    if (!self) return;

    // End/Disconnect/别处已经处理过 -> 不再重复上报，conn_ 也不归我们了
    if (!self->TakePending()) return;

    // TLS 层的 Shutdown 一般已经关了，这里再 Close 一次是幂等的：
    // 兜住"第二阶段在还没碰到连接时就直接失败"的情况（比如槽位不足）
    AsyncConnection* conn = self->conn_.exchange(nullptr, std::memory_order_acq_rel);
    if (conn) conn->Close();

    ESP_LOGW(TAG, "第二阶段建立失败（err=%d）", static_cast<int>(err));
    self->NotifyFail(err);
}


/// @brief 连接错误回调（后台线程）
void AsyncClient::OnConnError(void* arg, err_t err)
{
    auto* self = static_cast<AsyncClient*>(arg);
    if (!self) return;

    // 已经交付过 transport 的：这条错误后面必然跟一次 on_release_
    // （TryRelease 里），由 transport 的 ClosedCallback 告知，不重复上报。
    if (self->delivered_.exchange(false, std::memory_order_acq_rel)) {
        ESP_LOGD(TAG, "已交付连接出错 %d，交由 ClosedCallback 通知", static_cast<int>(err));
        return;
    }

    // 取权失败 = 已经报过一次（第二阶段失败 / transport 包装失败），
    // 或者已被 End/Disconnect 取消。建立阶段失败只报一次。
    if (!self->TakePending()) return;

    ESP_LOGW(TAG, "连接失败（err=%d）", static_cast<int>(err));
    self->NotifyFail(err);
}

/// @brief 取走"待交付 / 待上报"的状态
/// @note 交付与失败上报共用这一个开关，保证"成功"和"失败"里只有一个能
///       生效 —— 也顺手挡住 End()/Disconnect() 之后的迟到回调。
bool AsyncClient::TakePending()
{
    if (stopping_.load(std::memory_order_acquire)) return false;
    return connecting_.exchange(false, std::memory_order_acq_rel);
}

/// @brief 统一的上报口：复位状态 + 通知
/// @note 调用方必须已经 TakePending() 成功过（或者本来就是这条路径的所有者），
///       这里不再做闸门 —— 否则 OnConnected 里已经取过权的失败路径会被吞掉。
void AsyncClient::NotifyFail(int err)
{
    connecting_.store(false, std::memory_order_release);
    conn_.store(nullptr, std::memory_order_release);
    if (on_fail_) on_fail_(on_fail_ctx_, static_cast<err_t>(err));
}

/// @brief 把连接包成字节流
net::ITransport* AsyncClient::MakeTransport(AsyncConnection* conn)
{
    return make_transport_ ? make_transport_(conn, make_transport_ctx_)
                           : net::WrapConnection(conn);
}


// ============================================================
// 扫描任务
// ============================================================

/// @brief 事件处理扫描任务
bool AsyncClient::WakeScanner()
{
    if (stopping_.load(std::memory_order_acquire)) return false;

    // 在队 or 在跑
    if (scan_running_.exchange(true, std::memory_order_acq_rel)) return true;

    // 先计数再排队：节点可能在 Schedule 返回前就被后台跑完并析构
    scan_nodes_.fetch_add(1, std::memory_order_acq_rel);

    if (!MyBackground::GetInstance().Schedule(
        worker_name_,
        &AsyncClient::TcpScanTask,
        &AsyncClient::DropTcpScan,
        this)) 
    {
        scan_nodes_.fetch_sub(1, std::memory_order_acq_rel);
        scan_running_.store(false, std::memory_order_release);
        ESP_LOGE(TAG, "%s 调度失败", worker_name_);
        return false;
    }
    return true;
}

bool AsyncClient::TcpScanTask(void* arg)
{
    auto* self = static_cast<AsyncClient*>(arg);
    if (!self) return false;
    return ConnPump::ScanPass(self->registry_, &self->stopping_, &self->scan_running_);
}

void AsyncClient::DropTcpScan(void* arg)
{
    auto* self = static_cast<AsyncClient*>(arg);
    if (!self) return;

    if (self->scan_nodes_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
        self->scan_running_.store(false, std::memory_order_release);
    }
}


// ============================================================
// 停止
// ============================================================

/// @brief 停止：关掉本对象名下所有连接，并等它们归还连接池
/// @note 只停不销毁，停完还能再 Connect（登记表会复用）。
///       正常返回时所有 transport 的 ClosedCallback 都已跑完。
void AsyncClient::End()
{
    // 1. 停止标识：之后的 Wake 一律失败，不再接新活
    stopping_.store(true, std::memory_order_release);

    // 2. 取消排队中的扫描节点，等正在跑的那一棒收尾
    //    Clear 会给正在执行的那个打 cancelled 标，它返回后不再重排。
    auto& bg = MyBackground::GetInstance();
    bg.Clear(worker_name_);
    if (!bg.OnBackgroundThread()) {
        // @fix 原来写的是 pdMS_TO_TICKS(1)：CONFIG_FREERTOS_HZ=100 时它等于 0，
        //      vTaskDelay(0) 只 yield 不睡，500 次空转在微秒级烧完 —— 扫描任务
        //      根本来不及把节点析构掉，于是每次 End() 都误报"等待扫描收尾超时"，
        //      带着一个还没收尾的扫描任务去 Release registry，属于真 UAF 窗口。
        //      改成按 tick 计：1 tick 一睡，上限仍是 500 ms 的原始意图。
        const TickType_t kMaxWaitTicks = pdMS_TO_TICKS(500);
        TickType_t waited = 0;
        while (scan_nodes_.load(std::memory_order_acquire) != 0) {
            if (waited >= kMaxWaitTicks) {
                ESP_LOGW(TAG, "%s 等待扫描收尾超时，仍有 %u 未析构",
                         worker_name_, static_cast<unsigned>(scan_nodes_.load()));
                break;
            }
            vTaskDelay(1);
            ++waited;
        }
    }
    scan_running_.store(false, std::memory_order_release);

    // 3. 关掉本对象名下的连接（含建立中的那条）
    //    建立中的连接处于 k_TcpConnecting，Close 会把它推进到
    //    k_HalfClosedLocal；tcp_close 对 SYN_SENT 的 pcb 直接释放，不发 FIN。
    if (registry_) {
        registry_->CloseAll();
        if (!registry_->WaitDrained(500)) {
            ESP_LOGW(TAG, "停止时仍有 %u 条连接未归还，强制清理",
                     static_cast<unsigned>(registry_->AliveCount()));
        }
        registry_->Release();
    }

    conn_.store(nullptr, std::memory_order_release);
    connecting_.store(false, std::memory_order_release);
    delivered_.store(false, std::memory_order_release);
    // stopping_ 留为 true：从 End 到下一次 Connect 之间是"停止"状态，
    // 期间任何残留的 Pend 都不会再排一棒。Connect 会自己复位它。
}

#ifndef MY_ASYNCTCP_CONN_PUMP_H_
#define MY_ASYNCTCP_CONN_PUMP_H_

#include <atomic>
#include <cstdint>
#include "AsyncConnection.h"

class ConnRegistry;

/// @brief 连接事件泵：服务端与客户端共用的「扫描 + 分派」实现
///
/// 抽出来的理由不是省代码行数（虽然确实省了 ~200 行），而是让
/// 「事件位按什么顺序消费」只有一处定义。服务端和客户端各写一份的话，
/// 一旦位序或 Finish 的顺序分叉，症状是「某类事件偶发不处理」，
/// 只在并发下出现 —— 属于最难查的那一类。
///
/// 它与宿主的耦合只有三样：注册表、停止标志、扫描标记指针。
/// 宿主自己负责「什么时候排一棒」（Wake）和「节点析构时交还标记」（Drop），
/// 本结构只负责「一棒里干什么」。

/// @brief Connection 事件泵
struct ConnPump {
    /// @brief 扫描负责的事件位（服务端 / 客户端必须一致）
    static constexpr uint32_t kMask = kWorkRecv | kWorkSent | kWorkPoll | kWorkError | kWorkClose | kWorkConnected;

    /// @brief 接收：交付数据，或对 kPull 持有者响门铃
    static void Recv(AsyncConnection* conn);

    /// @brief 发送确认：把累计 ACK 摊到发送块上，池空则通知业务层续发
    static void Sent(AsyncConnection* conn);

    /// @brief 轮询：接收超时 + 兜底重驱动 + 业务 on_poll
    static void Poll(AsyncConnection* conn);

    /// @brief 错误 / 关闭 / 连接建立的处理体
    /// @note kWorkClose 没有正文：收尾的 TryClose 就是它的全部
    static void Error(AsyncConnection* conn, uint32_t work);

    /// @brief 注册表里是否还有连接欠着扫描位
    static bool AnyPending(const ConnRegistry* reg);

    /// @brief 扫描一次
    /// @param reg      宿主的活连接登记表
    /// @param stopping 宿主的停止标志（置位后本趟不再分派，也不重排）
    /// @param running  宿主的「已有一棒」标记（无残留时在这里交还并复查抢回）
    /// @return true = 本趟之后还有活，宿主应重排本节点
    static bool ScanPass(ConnRegistry* reg, const std::atomic<bool>* stopping, std::atomic<bool>* running);
};

#endif  // MY_ASYNCTCP_CONN_PUMP_H_

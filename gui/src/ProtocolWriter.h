#pragma once
// gui→core 消息构造（协议 §4；P1.5 反向通道）。
// 持 gui 侧 seq（从 0 起严格递增——与 core 侧同规则），经 MessageSource::Send 发出。
// ★ 不自行判断状态合法性（协议 §6 把按钮使能交给 state 驱动）——调用方负责。

#include "Json.h"

#include <string>
#include <vector>

class MessageSource;

class ProtocolWriter {
public:
    explicit ProtocolWriter(MessageSource& sink) : m_sink(sink) {}

    bool Hello(const std::string& guiVersion);                     // seq 0（收到 core hello 后）
    bool Prompt(const std::string& text, const std::string& clientId,
                const std::vector<std::string>& images = {}); // 仅 idle
    bool Workspace(const std::string& requestId, const std::string& path); // 仅 idle
    // ★ v4（P3.6）：model 切换请求（仅 idle；排队语义在 App）。context/maxOutput
    //   为 0 时省略字段（core 维持现值，§4）。
    // ★ 2026-10-27：增 `model`——同一提供商下换模型（core 用它覆盖注册表里的
    //   模型名）。空 ⇒ 不写字段，core 沿用已登记的名字（与旧行为一致）。
    // ★ v7（协议 §4 / §3.15）：权限模式切换请求（仅 idle；排队语义在 App）。
    bool Mode(const std::string& requestId, const std::string& mode);
    // ★ v7 增补（协议 §3.16）：回合级检查点撤销请求（仅 idle）。
    bool CheckpointRollback(const std::string& requestId, int turn, bool force = false);
    // ★ v6+（协议 §4）：MCP 配置热重载请求（仅 idle）。
    bool McpReload(const std::string& requestId);
    // ★ v7 增补（协议 §4）：取消定时器 / 终止后台作业（任意状态可发）。
    bool TimerCancel(const std::string& timerId);
    bool JobKill(const std::string& jobId);

    bool Model(const std::string& requestId, const std::string& provider,
               const std::string& model, int context, int maxOutput,
               const std::string& thinkingStyle = "",
               const std::string& thinkingEffort = "",
               const std::string& role = "");
    bool Cancel();                                                 // running
    bool Answer(const std::string& askId, const std::string& choice,
                const std::vector<std::string>& choices = {},
                const std::string& text = "");  // waiting
    bool Bye();                                                    // 关窗收尾

    long long LastSeqSent() const { return m_seq; }
    size_t SentCount() const { return m_sent; }

private:
    bool SendWith(json::Value payload);   // 注入 seq/ts → Send → 递增

    MessageSource& m_sink;
    long long m_seq = 0;
    size_t m_sent = 0;
};

package main

// script_llm.go —— 无凭据的确定性模型来源。
//
// 边界：这里只实现 llmStreamer，不拥有会话、不执行工具、不伪造工具结果。
// 工具仍由 session.chatLoop 真执行，ask/job/history/resume 全部复用真 core。
// 假 core 的 core/script.go 是随机语料 + 伪工具结果，不能直接用于证明 agent loop，
// 因此本文件刻意不依赖它；两者唯一的共同机械层仍是 internal/wire。
import (
	"context"
	"encoding/json"
	"fmt"
	"regexp"
	"runtime"
	"strings"
	"time"
)

const (
	scriptScenarioDemo = "demo"
	scriptScenarioJob  = "job"
)

var scriptJobIDFromStart = regexp.MustCompile(`(?m)^后台任务\s+(\S+)\s+已启动`)

type scriptLLM struct {
	scenario string
	model    string
	delay    time.Duration // 测试可置 0；默认只求流式肉眼可见，不模拟网络快慢
}

type scriptResponse struct {
	content   string
	reasoning string
	calls     []aggregatedCall
}

func normalizeScriptName(name string) (string, error) {
	switch strings.ToLower(strings.TrimSpace(name)) {
	case "", scriptScenarioDemo:
		return scriptScenarioDemo, nil
	case scriptScenarioJob:
		return scriptScenarioJob, nil
	default:
		return "", fmt.Errorf("未知 --script=%q（可用：demo / job）", name)
	}
}

func newScriptLLM(cfg llmConfig) (*scriptLLM, error) {
	scenario, err := normalizeScriptName(cfg.Script)
	if err != nil {
		return nil, err
	}
	model := strings.TrimSpace(cfg.Model)
	if model == "" {
		model = "script-" + scenario
	}
	return &scriptLLM{scenario: scenario, model: model, delay: 4 * time.Millisecond}, nil
}

func (s *scriptLLM) Model() string { return s.model }

// Stream：根据当前 user 轮的真实消息决定下一步。无内部轮次计数器，resume 后无需恢复；
// tools == nil 是摘要/收敛请求，只返回文本，绝不能发工具调用。
func (s *scriptLLM) Stream(ctx context.Context, msgs []chatMessage, tools []toolDef,
	onDelta func(content, reasoning string), _ func(llmRetryEvent)) ([]aggregatedCall, *chatUsage, error) {
	if err := ctx.Err(); err != nil {
		return nil, nil, err
	}
	resp := s.next(msgs, tools)
	if err := s.emitText(ctx, resp, onDelta); err != nil {
		return nil, nil, err
	}
	// script 没有网络，usage 保持 nil：D1 只发 API 真值，不把本地估算伪装成 token 读数。
	return resp.calls, nil, nil
}

func (s *scriptLLM) emitText(ctx context.Context, resp scriptResponse, onDelta func(string, string)) error {
	if onDelta == nil {
		return nil
	}
	for _, part := range []struct {
		text string
		kind string
	}{{resp.reasoning, "reasoning"}, {resp.content, "content"}} {
		for _, chunk := range chunkScriptText(part.text) {
			if err := ctx.Err(); err != nil {
				return err
			}
			if part.kind == "reasoning" {
				onDelta("", chunk)
			} else {
				onDelta(chunk, "")
			}
			if s.delay > 0 {
				timer := time.NewTimer(s.delay)
				select {
				case <-ctx.Done():
					timer.Stop()
					return ctx.Err()
				case <-timer.C:
				}
			}
		}
	}
	return ctx.Err()
}

func chunkScriptText(text string) []string {
	runes := []rune(text)
	var out []string
	for len(runes) > 0 {
		n := 18
		if len(runes) < n {
			n = len(runes)
		}
		out = append(out, string(runes[:n]))
		runes = runes[n:]
	}
	return out
}

// scriptCurrentTurn：只取最后一条 user 之后的消息；系统提示与 resume 的旧轮次都不参与。
func scriptCurrentTurn(msgs []chatMessage) []chatMessage {
	start := 0
	for i := len(msgs) - 1; i >= 0; i-- {
		if msgs[i].Role == "user" {
			start = i
			break
		}
	}
	return msgs[start:]
}

func (s *scriptLLM) next(msgs []chatMessage, tools []toolDef) scriptResponse {
	turn := scriptCurrentTurn(msgs)
	if len(tools) == 0 {
		return scriptResponse{content: scriptConvergenceText(turn)}
	}
	results := scriptToolResults(turn)
	var resp scriptResponse
	switch s.scenario {
	case scriptScenarioJob:
		resp = s.nextJob(turn, results)
	default:
		resp = s.nextDemo(turn, results)
	}
	// 用完整历史长度而非剧本步骤名生成 id：同一 demo 第二轮、resume 后都不能
	// 复用上一轮的 tool_call id。每个步骤只发一个调用，下标仍为后续扩展留位。
	for i := range resp.calls {
		resp.calls[i].ID = fmt.Sprintf("script-call-%d-%d", len(msgs), i)
	}
	return resp
}

func (s *scriptLLM) nextDemo(turn []chatMessage, results []string) scriptResponse {
	switch len(results) {
	case 0:
		return scriptResponse{
			reasoning: "先确认工作区里有什么，再请求一次需要授权的写入。",
			content:   "先列出当前工作区；随后会请求写入 `.ecdi/script-demo.txt`，你可以允许或拒绝。",
			calls:     []aggregatedCall{scriptCall("demo-list", "list_dir", map[string]any{"path": "."})},
		}
	case 1:
		return scriptResponse{
			reasoning: "目录结果已作为真实 tool 消息回到模型侧；现在请求写入。",
			content:   fmt.Sprintf("目录工具返回了 %d 个字符。下一步申请写入演示文件。", len(results[0])),
			calls: []aggregatedCall{scriptCall("demo-write", "write_file", map[string]any{
				"path": ".ecdi/script-demo.txt",
				"content": "ECDI script provider demo\n" +
					"这行文字只有在你批准写入后才会出现在磁盘上。\n",
			})},
		}
	default:
		last := results[len(results)-1]
		if strings.Contains(last, "用户拒绝") {
			return scriptResponse{content: "已按你的选择跳过写入，未创建或覆盖演示文件。"}
		}
		if strings.Contains(last, "已新建") || strings.Contains(last, "已覆盖") {
			return scriptResponse{content: "演示完成。真实工具返回：" + clipScriptText(last, 400)}
		}
		return scriptResponse{content: "演示已结束，但写入没有成功。真实工具返回：" + clipScriptText(last, 400)}
	}
}

func (s *scriptLLM) nextJob(turn []chatMessage, results []string) scriptResponse {
	switch len(results) {
	case 0:
		return scriptResponse{
			reasoning: "发起一条真实后台命令，再读取其输出。",
			content:   "申请启动一个短暂的后台作业；批准后会看到真实 job start/output/end。",
			calls: []aggregatedCall{scriptCall("job-start", "run_command", map[string]any{
				"command":    scriptJobCommand(),
				"background": true,
			})},
		}
	case 1:
		id := scriptJobIDFromStart.FindStringSubmatch(results[0])
		if len(id) != 2 {
			return scriptResponse{content: "后台命令没有返回可识别的 job id，停止继续调用。工具返回：" + clipScriptText(results[0], 400)}
		}
		return scriptResponse{
			content: fmt.Sprintf("作业 %s 已启动，读取其增量输出。", id[1]),
			calls:   []aggregatedCall{scriptCall("job-output-1", "job_output", map[string]any{"job_id": id[1], "wait_seconds": 5})},
		}
	case 2:
		id := scriptJobIDFromStart.FindStringSubmatch(results[0])
		if len(id) != 2 {
			return scriptResponse{content: "无法从启动结果恢复 job id，停止调用。"}
		}
		return scriptResponse{
			content: "再读一次输出，给短暂命令留出退出时间。",
			calls:   []aggregatedCall{scriptCall("job-output-2", "job_output", map[string]any{"job_id": id[1], "wait_seconds": 5})},
		}
	case 3:
		return scriptResponse{
			content: "后台作业流程完成，查询本会话作业状态。",
			calls:   []aggregatedCall{scriptCall("job-list", "job_list", map[string]any{})},
		}
	default:
		return scriptResponse{content: "后台作业流程完成。作业状态：" + clipScriptText(results[len(results)-1], 800)}
	}
}

func scriptJobCommand() string {
	if runtime.GOOS == "windows" {
		return "echo ECDI-script-job && ping -n 3 127.0.0.1"
	}
	return "echo ECDI-script-job; sleep 2"
}

// scriptCall：先以剧本步骤名构造可读 id，next() 再按完整历史长度重写为唯一 id。
func scriptCall(step, name string, args any) aggregatedCall {
	raw, err := json.Marshal(args)
	if err != nil {
		panic(err) // 参数均为本文件构造的 JSON 安全值；失败即编程错误
	}
	return aggregatedCall{ID: "script-" + step, Name: name, Arguments: string(raw)}
}

func scriptToolResults(turn []chatMessage) []string {
	var out []string
	for _, m := range turn {
		if m.Role == "tool" {
			out = append(out, m.Content)
		}
	}
	return out
}

func scriptConvergenceText(turn []chatMessage) string {
	results := scriptToolResults(turn)
	if len(results) > 0 {
		return "本地剧本收敛：" + clipScriptText(results[len(results)-1], 800)
	}
	for i := len(turn) - 1; i >= 0; i-- {
		if turn[i].Role == "user" {
			return "本地剧本摘要：已处理本轮请求（" + clipScriptText(turn[i].Content, 120) + "）。"
		}
	}
	return "本地剧本摘要：没有可展开的工具步骤。"
}

func clipScriptText(text string, limit int) string {
	runes := []rune(text)
	if len(runes) <= limit {
		return text
	}
	return string(runes[:limit]) + "…"
}

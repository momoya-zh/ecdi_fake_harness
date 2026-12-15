// llm.go —— OpenAI 兼容端点的流式客户端（P3 规格 §1.1 条 2）。
//
// 职责边界：本文件**不知道协议的存在**——它只把 HTTP/SSE 流变成结构化的
// delta 回调与聚合结果，协议映射（block_start/delta/ask/...）全部在 session.go。
// 这样 llm 层可以单独用脚本化 SSE 服务器做离线 E2E（真 API key 到位前验收）。
//
// 零第三方依赖（P3 规格 D1）：SSE 是纯文本协议，标准库足够。
//
// 兼容面：OpenAI 兼容端点普遍认 `chat/completions` + `stream:true`；
// 思维链字段兼容 `reasoning_content`（GLM / DeepSeek）与 `reasoning` 两种拼写。
// usage 只有在请求带 `stream_options.include_usage` 时才保证出现在末尾块。

package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/tls"
	"crypto/x509"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const (
	llmDriverOpenAI = "openai"
	llmDriverScript = "script"

	llmAPIFormatOpenAIChat      = "openai-chat"
	llmAPIFormatOpenAIResponses = "openai-responses"
	llmAPIFormatAnthropic       = "anthropic"

	llmDefaultMaxRetries     = 5
	llmDefaultIdleTimeout    = 60 * time.Second
	llmDefaultRequestTimeout = 600 * time.Second

	llmDialTimeout           = 15 * time.Second
	llmTCPKeepAlive          = 30 * time.Second
	llmTLSHandshakeTimeout   = 15 * time.Second
	llmResponseHeaderTimeout = 60 * time.Second
	llmIdleConnTimeout       = 90 * time.Second
	llmMaxRetryAfter         = 30 * time.Second
)

var llmDefaultRetryBackoffs = []time.Duration{
	1 * time.Second,
	2 * time.Second,
	4 * time.Second,
	8 * time.Second,
	16 * time.Second,
	24 * time.Second,
}

// llmConfig = 端点参数（P3 规格 §4.1；不绑定厂商）。
// ★ v4（P3.6）：ProviderID/Context/MaxOutput 支持热切换——`model` 消息
//   （协议 §4）在轮间整体替换这份配置；Context 是 usage 分母（§3.7 按轮覆盖）。
type llmConfig struct {
	Driver         string // openai（默认）/ script；ProviderID 是身份，不是驱动类型
	APIFormat      string // openai-chat（默认）/ openai-responses / anthropic
	Script         string // script 驱动：demo / job
	BaseURL        string // 如 https://open.bigmodel.cn/api/paas/v4（不含 /chat/completions）
	Model          string
	Key            string
	ProviderID     string // 提供商 id（model 消息按它寻址；与 GUI 配置文件同一命名）
	Context        int    // 上下文容量分母；0 = usage 不带 context（GUI 显示 —）
	MaxOutput      int    // 请求体 max_tokens；0 = 不发（端点默认）
	ThinkingStyle  string // 思考参数协议风格：reasoning_effort / thinking / enable_thinking；空 = 不发
	ThinkingEffort string // 思考开关或强度：off / on / low / medium / high / 自定义；空 = 不发
}

type llmStreamResult struct {
	Calls              []aggregatedCall
	Usage              *chatUsage
	FinishReason       string
	ReasoningSignature string
	RedactedThinking   []string
	// Terminated = 本轮流见到了协议终止符（chat 的 [DONE] / finish_reason，
	// anthropic 的 message_stop，responses 的 response.completed/incomplete/failed）。
	// term 为 false 表示 TCP 干净关闭但流没走到终点——半截流不得算成功
	// （半截 tool_calls 参数会被当成合法调用执行，半截正文会污染 history）。
	Terminated bool
}

// errStreamUnterminated：SSE 读到 EOF 却没见到协议终止符。
// 归为**可重试**（连接本身是好的，重发一次通常能拿到完整流）；
// 重试耗尽后由 Stream 作为错误返回，本轮不落历史。
var errStreamUnterminated = errors.New("流提前结束：未收到协议终止符")

// llmStreamer = 模型来源的唯一契约。HTTP 与 script 都必须走同一套 agent loop；
// 不为演示另建 session，避免工具执行、ask、持久化和 job 出现第二套语义。
type llmStreamer interface {
	Stream(ctx context.Context, msgs []chatMessage, tools []toolDef,
		onDelta func(content, reasoning string), onRetry func(llmRetryEvent)) (*llmStreamResult, error)
	Model() string
}

type llmCodec interface {
	EndpointURL(baseURL string) string
	SetHeaders(req *http.Request, cfg llmConfig)
	BuildPayload(cfg llmConfig, msgs []chatMessage, tools []toolDef) ([]byte, error)
	ParseSSE(ctx context.Context, r io.Reader, onDelta func(content, reasoning string),
		log func(string, ...any)) (res *llmStreamResult, hadPartial bool, err error)
}

func normalizeAPIFormat(raw string) (string, error) {
	switch strings.ToLower(strings.TrimSpace(raw)) {
	case "", llmAPIFormatOpenAIChat:
		return llmAPIFormatOpenAIChat, nil
	case llmAPIFormatOpenAIResponses:
		return llmAPIFormatOpenAIResponses, nil
	case llmAPIFormatAnthropic:
		return llmAPIFormatAnthropic, nil
	default:
		return "", fmt.Errorf("未知 API 协议格式 %q（可用：openai-chat / openai-responses / anthropic）", raw)
	}
}

func codecForAPIFormat(format string) (llmCodec, error) {
	norm, err := normalizeAPIFormat(format)
	if err != nil {
		return nil, err
	}
	switch norm {
	case llmAPIFormatOpenAIResponses:
		return openaiResponsesCodec{}, nil
	case llmAPIFormatAnthropic:
		return anthropicCodec{}, nil
	default:
		return openaiChatCodec{}, nil
	}
}

type llmClient struct {
	cfg   llmConfig
	codec llmCodec
	hc    *http.Client
	log   func(string, ...any)

	mu            sync.Mutex
	http1Fallback bool
	hc1           *http.Client

	maxRetries     int
	retryBackoffs  []time.Duration
	idleTimeout    time.Duration
	requestTimeout time.Duration
	retryWait      func(ctx context.Context, d time.Duration) error // nil = time.NewTimer
}

func (c *llmClient) httpClient() (hc *http.Client, usingHTTP1 bool) {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.http1Fallback && c.hc1 != nil {
		return c.hc1, true
	}
	return c.hc, false
}

// downgradeToHTTP1：遇到 HTTP/2 协议/帧错误（如杀软 HTTPS 扫描代理在 SETTINGS 帧前
// 发送 WINDOW_UPDATE 导致的 PROTOCOL_ERROR）时，将当前客户端切换为纯 HTTP/1.1，
// 后续请求直接复用 HTTP/1.1 不再重复撞坑。返回值表示本次是否首次完成降级。
func (c *llmClient) downgradeToHTTP1() bool {
	c.mu.Lock()
	defer c.mu.Unlock()
	if c.http1Fallback {
		return false
	}
	var tr1 *http.Transport
	if c.hc != nil {
		if tr, ok := c.hc.Transport.(*http.Transport); ok && tr != nil {
			tr1 = tr.Clone()
			tr.CloseIdleConnections()
		}
	}
	if tr1 == nil {
		tr1 = &http.Transport{
			Proxy: http.ProxyFromEnvironment,
			DialContext: (&net.Dialer{
				Timeout:   llmDialTimeout,
				KeepAlive: llmTCPKeepAlive,
			}).DialContext,
			TLSHandshakeTimeout:   llmTLSHandshakeTimeout,
			ResponseHeaderTimeout: llmResponseHeaderTimeout,
			IdleConnTimeout:       llmIdleConnTimeout,
		}
	}
	var p http.Protocols
	p.SetHTTP1(true)
	tr1.Protocols = &p
	tr1.ForceAttemptHTTP2 = false
	tr1.TLSNextProto = nil
	if tr1.TLSClientConfig != nil && len(tr1.TLSClientConfig.NextProtos) > 0 {
		tr1.TLSClientConfig.NextProtos = nil
	}
	hc1 := &http.Client{Transport: tr1}
	if c.hc != nil {
		hc1.CheckRedirect = c.hc.CheckRedirect
		hc1.Jar = c.hc.Jar
		hc1.Timeout = c.hc.Timeout
	}
	c.hc1 = hc1
	c.http1Fallback = true
	return true
}

func newLLMClient(cfg llmConfig, log func(string, ...any)) *llmClient {
	var tr *http.Transport
	if base, ok := http.DefaultTransport.(*http.Transport); ok && base != nil {
		tr = base.Clone()
	} else {
		tr = &http.Transport{
			Proxy:             http.ProxyFromEnvironment,
			ForceAttemptHTTP2: true,
		}
	}
	// 整体不设 http.Client.Timeout（流式生成可持续数分钟）；传输层给拨号、
	// TCP KeepAlive、TLS 握手、首字节与空闲连接回收的合理上界。
	tr.DialContext = (&net.Dialer{
		Timeout:   llmDialTimeout,
		KeepAlive: llmTCPKeepAlive,
	}).DialContext
	tr.TLSHandshakeTimeout = llmTLSHandshakeTimeout
	tr.ResponseHeaderTimeout = llmResponseHeaderTimeout
	tr.IdleConnTimeout = llmIdleConnTimeout

	codec, err := codecForAPIFormat(cfg.APIFormat)
	if err != nil {
		codec = openaiChatCodec{}
	}
	return &llmClient{
		cfg:   cfg,
		codec: codec,
		hc: &http.Client{
			Transport: tr,
		},
		log:            log,
		maxRetries:     llmDefaultMaxRetries,
		retryBackoffs:  llmDefaultRetryBackoffs,
		idleTimeout:    llmDefaultIdleTimeout,
		requestTimeout: llmDefaultRequestTimeout,
	}
}

func newLLMStreamer(cfg llmConfig, log func(string, ...any)) (llmStreamer, error) {
	switch strings.ToLower(strings.TrimSpace(cfg.Driver)) {
	case "", llmDriverOpenAI:
		norm, err := normalizeAPIFormat(cfg.APIFormat)
		if err != nil {
			return nil, err
		}
		cfg.APIFormat = norm
		return newLLMClient(cfg, log), nil
	case llmDriverScript:
		return newScriptLLM(cfg)
	default:
		return nil, fmt.Errorf("未知 LLM provider %q（可用：openai / script）", cfg.Driver)
	}
}

func (c *llmClient) Model() string { return c.cfg.Model }

// ── 请求侧类型 ──────────────────────────────────────────────────

// chatMessage = 对话历史的一条。一个结构体覆盖三种角色（OpenAI 兼容形态）：
//   user / system：只 Content；
//   assistant：Content + ToolCalls（模型上一轮发起的调用，必须原样回传）；
//   tool：ToolCallID + Content（工具结果回给模型）。
type chatMessage struct {
	Role               string        `json:"role"`
	Content            string        `json:"content"`
	Images             []chatImage   `json:"-"`
	// ★ B2（请求体卫生）：reasoning_content 是**响应侧**字段。带 omitempty 反序列化时
	//   会把同轮工具循环内的思维链原样回传给任何 chat 兼容端点（DeepSeek 白花 token，
	//   严格网关直接 400）。anthropic codec 直接读字段构造 thinking 块，不从 JSON 取。
	ReasoningContent   string        `json:"-"`
	ReasoningSignature string        `json:"-"`
	RedactedThinking   []string      `json:"-"`
	ModelTag           string        `json:"-"`
	OrchPhase          string        `json:"-"`
	ToolCalls          []apiToolCall `json:"tool_calls,omitempty"`
	ToolCallID         string        `json:"tool_call_id,omitempty"`
}

// apiToolCall = assistant 消息里的工具调用（回传给 API 的形态）。
// Index 只在**流式响应**（tool_delta）里存在，请求侧没有这个字段的位置（B2）。
type apiToolCall struct {
	ID       string   `json:"id"`
	Type     string   `json:"type"` // 恒 "function"
	Index    int      `json:"-"`
	Function funcSpec `json:"function"`
}

type funcSpec struct {
	Name      string `json:"name"`
	Arguments string `json:"arguments"` // JSON 字符串（OpenAI 兼容约定，不是对象）
}

// toolDef = 工具定义（JSON Schema 形式上交 API）。
type toolDef struct {
	Name        string         `json:"name"`
	Description string         `json:"description"`
	Parameters  map[string]any `json:"parameters"`
}

// toolEnvelope = OpenAI 兼容协议的 tools 包装层：
// `{"type":"function","function":{name,description,parameters}}`。
// ★ 实测（2026-10-24 云知声）：裸的 toolDef 会被
// `'tools[0].type' must be 'function'` 拒绝——离线脚本服务器只记录不校验，
// 这类 schema 错误正是真 API 验收要抓的（规格 §8.3 的分工）。
type toolEnvelope struct {
	Type     string  `json:"type"`
	Function toolDef `json:"function"`
}

type chatUsage struct {
	PromptTokens     int `json:"prompt_tokens"`
	CompletionTokens int `json:"completion_tokens"`
}

// ── 流式事件 ────────────────────────────────────────────────────

// toolDelta = 一片 tool_calls 增量。id/name 只在首片出现；Arguments 是**分片**，
// 必须按 index 顺序拼接——这正是「聚合」存在的原因（模型把 JSON 参数撕成
// 几十片发过来，直接用最后一片会拿到半截 JSON）。解析目标见 streamChunk.toolDelta0。

// aggregatedCall = 聚合完成的一次工具调用（Stream 的返回值之一）。
type aggregatedCall struct {
	ID        string
	Name      string
	Arguments string
}

type llmRetryEvent struct {
	Attempt       int
	MaxRetries    int
	Delay         time.Duration
	Err           error
	HadPartialOut bool
}

type llmHTTPError struct {
	statusCode int
	status     string
	body       string
	retryAfter time.Duration
}

func (e *llmHTTPError) Error() string {
	return fmt.Sprintf("API 返回 %s: %s", e.status, e.body)
}

func (e *llmHTTPError) retryable() bool {
	switch e.statusCode {
	case http.StatusRequestTimeout,
		http.StatusTooManyRequests,
		http.StatusInternalServerError,
		http.StatusBadGateway,
		http.StatusServiceUnavailable,
		http.StatusGatewayTimeout:
		return true
	default:
		return e.statusCode >= 520 && e.statusCode <= 529
	}
}

type streamIdleTimeoutError struct {
	timeout time.Duration
}

func (e *streamIdleTimeoutError) Error() string {
	return fmt.Sprintf("流内超时（%s 无数据）", formatRetryDelay(e.timeout))
}

type attemptTimeoutError struct {
	timeout time.Duration
}

func (e *attemptTimeoutError) Error() string {
	return fmt.Sprintf("请求超时（%s 无进展）", formatRetryDelay(e.timeout))
}

func formatRetryDelay(d time.Duration) string {
	if d >= time.Second && d%time.Second == 0 {
		return fmt.Sprintf("%ds", int(d/time.Second))
	}
	return d.String()
}

func parseRetryAfter(val string) time.Duration {
	val = strings.TrimSpace(val)
	if val == "" {
		return 0
	}
	secs, err := strconv.Atoi(val)
	if err != nil || secs <= 0 {
		return 0
	}
	d := time.Duration(secs) * time.Second
	if d > llmMaxRetryAfter {
		return llmMaxRetryAfter
	}
	return d
}

// isHTTP2TransportError：识别 Go 标准库 net/http 未导出的 HTTP/2 连接/流/协议错误
// （http2ConnectionError / http2StreamError / http2GoAwayError 等）。
// 这些错误既不实现 net.Error 也不是 *net.OpError，必须单独识别以支持降级与重试。
func isHTTP2TransportError(err error) bool {
	if err == nil || errors.Is(err, context.Canceled) || errors.Is(err, context.DeadlineExceeded) || errors.Is(err, bufio.ErrTooLong) {
		return false
	}
	var httpErr *llmHTTPError
	if errors.As(err, &httpErr) {
		return false
	}
	msg := err.Error()
	var urlErr *url.Error
	if errors.As(err, &urlErr) && urlErr.Err != nil {
		if errors.Is(urlErr.Err, context.Canceled) || errors.Is(urlErr.Err, context.DeadlineExceeded) {
			return false
		}
		msg = urlErr.Err.Error()
	}
	return strings.Contains(msg, "connection error:") ||
		strings.Contains(msg, "stream error:") ||
		strings.Contains(msg, "http2:") ||
		strings.Contains(msg, "PROTOCOL_ERROR")
}

// isPermanentNetworkError：DNS 不存在 / 证书类错误 / 连接被拒——重试一万次也一样。
// ★ C2：这些错误都实现了 net.Error（或包在 url.Error 里），不显式排掉就会被
//   「任何 net.Error → 可重试」的旧逻辑吃满退避表（~31s）才报“host 写错了”。
func isPermanentNetworkError(err error) bool {
	if err == nil {
		return false
	}
	var dnsErr *net.DNSError
	if errors.As(err, &dnsErr) && dnsErr.IsNotFound {
		return true
	}
	var certErr *tls.CertificateVerificationError
	if errors.As(err, &certErr) {
		return true
	}
	var unknownAuthErr x509.UnknownAuthorityError
	if errors.As(err, &unknownAuthErr) {
		return true
	}
	var hostErr x509.HostnameError
	if errors.As(err, &hostErr) {
		return true
	}
	var invalidErr x509.CertificateInvalidError
	if errors.As(err, &invalidErr) {
		return true
	}
	return errors.Is(err, syscall.ECONNREFUSED) ||
		(runtime.GOOS == "windows" && errors.Is(err, syscall.Errno(10061)))
}

func isRetryableLLMError(err error) (bool, time.Duration) {
	if err == nil {
		return false, 0
	}
	if errors.Is(err, context.Canceled) || errors.Is(err, bufio.ErrTooLong) {
		return false, 0
	}
	var idleErr *streamIdleTimeoutError
	if errors.As(err, &idleErr) {
		return true, 0
	}
	var attemptErr *attemptTimeoutError
	if errors.As(err, &attemptErr) {
		return true, 0
	}
	var httpErr *llmHTTPError
	if errors.As(err, &httpErr) {
		return httpErr.retryable(), httpErr.retryAfter
	}
	if isPermanentNetworkError(err) {
		return false, 0
	}
	var urlErr *url.Error
	if errors.As(err, &urlErr) {
		if errors.Is(urlErr.Err, context.Canceled) {
			return false, 0
		}
		var netErr net.Error
		if errors.As(urlErr.Err, &netErr) {
			return true, 0
		}
		if errors.Is(urlErr.Err, io.EOF) || errors.Is(urlErr.Err, io.ErrUnexpectedEOF) {
			return true, 0
		}
		var opErr *net.OpError
		if errors.As(urlErr.Err, &opErr) {
			return true, 0
		}
		if isHTTP2TransportError(urlErr) {
			return true, 0
		}
		return false, 0
	}
	if isHTTP2TransportError(err) {
		return true, 0
	}
	if errors.Is(err, io.EOF) || errors.Is(err, io.ErrUnexpectedEOF) {
		return true, 0
	}
	var netErr net.Error
	if errors.As(err, &netErr) {
		return true, 0
	}
	var opErr *net.OpError
	if errors.As(err, &opErr) {
		return true, 0
	}
	if errors.Is(err, errStreamUnterminated) {
		return true, 0
	}
	if strings.HasPrefix(err.Error(), "读取流中断: ") {
		return true, 0
	}
	return false, 0
}

// idleTimeoutReader：流内无数据超过 timeout ⇒ 取消请求。
// ★ C3：单 timer 复用（旧实现每次 Read 都 time.AfterFunc，SSE 小行几千次读
//   就是几千个定时器）。用 gen/armGen 保证在途回调不会误自杀：
//   Read 前 gen++ 并记 armGen = gen；Read 返回后再 gen++（作废回调）。
//   回调触发时仅当 gen == armGen（仍在同一次阻塞读）才视为超时。
type idleTimeoutReader struct {
	rc       io.ReadCloser
	timeout  time.Duration
	onIdle   func()
	timedOut atomic.Bool

	mu    sync.Mutex
	timer *time.Timer
	armed bool
}

func (r *idleTimeoutReader) Stop() {
	r.mu.Lock()
	r.armed = false
	if r.timer != nil {
		r.timer.Stop()
		r.timer = nil
	}
	r.mu.Unlock()
}

func (r *idleTimeoutReader) Read(p []byte) (int, error) {
	if r.timeout <= 0 {
		return r.rc.Read(p)
	}
	r.mu.Lock()
	r.armed = true
	if r.timer == nil {
		var self *time.Timer
		self = time.AfterFunc(r.timeout, func() {
			r.mu.Lock()
			hit := r.armed && r.timer == self
			if hit {
				r.armed = false
				r.timer = nil
			}
			r.mu.Unlock()
			if hit {
				r.timedOut.Store(true)
				if r.onIdle != nil {
					r.onIdle()
				}
			}
		})
		r.timer = self
	} else {
		r.timer.Reset(r.timeout)
	}
	r.mu.Unlock()

	n, err := r.rc.Read(p)

	r.mu.Lock()
	r.armed = false
	if r.timer != nil && !r.timer.Stop() {
		r.timer = nil
	}
	timedOut := r.timedOut.Load()
	r.mu.Unlock()
	if timedOut && err != nil {
		return n, &streamIdleTimeoutError{timeout: r.timeout}
	}
	return n, err
}

func (c *llmClient) effMaxRetries() int {
	if c.maxRetries < 0 {
		return 0
	}
	return c.maxRetries
}

func (c *llmClient) effIdleTimeout() time.Duration {
	if c.idleTimeout <= 0 {
		return 0
	}
	return c.idleTimeout
}

func (c *llmClient) effRequestTimeout() time.Duration {
	if c.requestTimeout <= 0 {
		return llmDefaultRequestTimeout
	}
	return c.requestTimeout
}

func (c *llmClient) backoffFor(attempt int) time.Duration {
	backoffs := c.retryBackoffs
	if len(backoffs) == 0 {
		backoffs = llmDefaultRetryBackoffs
	}
	if attempt < 0 {
		attempt = 0
	}
	if attempt >= len(backoffs) {
		return backoffs[len(backoffs)-1]
	}
	return backoffs[attempt]
}

func (c *llmClient) waitRetry(ctx context.Context, d time.Duration) error {
	if c.retryWait != nil {
		return c.retryWait(ctx, d)
	}
	if d <= 0 {
		return ctx.Err()
	}
	timer := time.NewTimer(d)
	defer timer.Stop()
	select {
	case <-ctx.Done():
		return ctx.Err()
	case <-timer.C:
		return nil
	}
}

// Stream：一轮 LLM 请求（可能含工具调用）。onDelta 在收到正文/思维链增量时被调
// （两参可为空串；空串不调）。遇到可重试的网络/服务端错误时按指数退避自动重连，
// 每次重试前触发 onRetry 回调让调用方清理残块并向用户展示可见提示。
//
// ctx 取消 = 用户 cancel / 外部超时：立刻中断 SSE 读并返回 ctx.Err()，不重试。
func (c *llmClient) Stream(ctx context.Context, msgs []chatMessage, tools []toolDef,
	onDelta func(content, reasoning string), onRetry func(llmRetryEvent)) (*llmStreamResult, error) {

	codec := c.codec
	if codec == nil {
		var err error
		codec, err = codecForAPIFormat(c.cfg.APIFormat)
		if err != nil {
			return nil, err
		}
	}
	payload, err := codec.BuildPayload(c.cfg, msgs, tools)
	if err != nil {
		return nil, fmt.Errorf("编码请求失败: %w", err)
	}

	urlStr := codec.EndpointURL(c.cfg.BaseURL)
	maxRetries := c.effMaxRetries()
	h2FallbackTried := false

	for attempt := 0; ; attempt++ {
		res, hadPartial, usedHTTP1, err := c.streamOnce(ctx, codec, urlStr, payload, onDelta)
		if err == nil {
			return res, nil
		}
		if ctx.Err() != nil {
			return res, ctx.Err()
		}
		// HTTP/2 协议/帧错误：立即无缝降级到 HTTP/1.1 重试一次，不消耗退避等待。
		// 若已有残缺输出，仍触发 onRetry 让调用方清理半截块。
		if !usedHTTP1 && !h2FallbackTried && isHTTP2TransportError(err) {
			h2FallbackTried = true
			if c.downgradeToHTTP1() && c.log != nil {
				c.log("HTTP/2 协议错误（%v），已自动降级为 HTTP/1.1 重试", err)
			}
			if hadPartial && onRetry != nil {
				onRetry(llmRetryEvent{
					Attempt:       attempt + 1,
					MaxRetries:    maxRetries,
					Delay:         0,
					Err:           err,
					HadPartialOut: true,
				})
			}
			attempt--
			continue
		}
		retryable, retryAfter := isRetryableLLMError(err)
		if !retryable || attempt >= maxRetries {
			if attempt > 0 && retryable {
				return res, fmt.Errorf("已重试 %d 次仍失败：%w", attempt, err)
			}
			return res, err
		}
		delay := c.backoffFor(attempt)
		if retryAfter > delay {
			delay = retryAfter
		}
		if onRetry != nil {
			onRetry(llmRetryEvent{
				Attempt:       attempt + 1,
				MaxRetries:    maxRetries,
				Delay:         delay,
				Err:           err,
				HadPartialOut: hadPartial,
			})
		}
		if werr := c.waitRetry(ctx, delay); werr != nil {
			return nil, werr
		}
	}
}

func (c *llmClient) streamOnce(ctx context.Context, codec llmCodec, urlStr string, payload []byte,
	onDelta func(content, reasoning string)) (res *llmStreamResult, hadPartial bool, usedHTTP1 bool, err error) {

	// 请求级 deadline：流挂着不动（服务端断流不发 FIN）时兜底。
	// 10 分钟足够覆盖长思维链；用户 cancel 随时能提前打断。
	reqTimeout := c.effRequestTimeout()
	attemptCtx, cancelAttempt := context.WithTimeout(ctx, reqTimeout)
	defer cancelAttempt()

	req, err := http.NewRequestWithContext(attemptCtx, http.MethodPost, urlStr, bytes.NewReader(payload))
	if err != nil {
		return nil, false, false, fmt.Errorf("构造请求失败: %w", err)
	}
	codec.SetHeaders(req, c.cfg)

	hc, usedHTTP1 := c.httpClient()
	resp, err := hc.Do(req)
	if err != nil {
		// cancel 与超时在这里都表现为 Do 出错；区分开，GUI 的提示才有意义。
		if ctx.Err() != nil {
			return nil, false, usedHTTP1, ctx.Err() // 用户主动取消
		}
		if attemptCtx.Err() == context.DeadlineExceeded {
			return nil, false, usedHTTP1, &attemptTimeoutError{timeout: reqTimeout}
		}
		return nil, false, usedHTTP1, fmt.Errorf("请求失败: %w", err)
	}
	defer resp.Body.Close()

	if resp.StatusCode != http.StatusOK {
		snippet, _ := io.ReadAll(io.LimitReader(resp.Body, 2048))
		return nil, false, usedHTTP1, &llmHTTPError{
			statusCode: resp.StatusCode,
			status:     resp.Status,
			body:       strings.TrimSpace(string(snippet)),
			retryAfter: parseRetryAfter(resp.Header.Get("Retry-After")),
		}
	}

	idleReader := &idleTimeoutReader{
		rc:      resp.Body,
		timeout: c.effIdleTimeout(),
		onIdle: func() {
			cancelAttempt()
			_ = resp.Body.Close()
		},
	}
	defer idleReader.Stop()

	res, hadPartial, err = codec.ParseSSE(ctx, idleReader, onDelta, c.log)
	if err != nil {
		if ctx.Err() != nil {
			return res, hadPartial, usedHTTP1, ctx.Err()
		}
		if idleReader.timedOut.Load() {
			return res, hadPartial, usedHTTP1, &streamIdleTimeoutError{timeout: c.effIdleTimeout()}
		}
		if attemptCtx.Err() == context.DeadlineExceeded {
			return res, hadPartial, usedHTTP1, &attemptTimeoutError{timeout: reqTimeout}
		}
		var httpErr *llmHTTPError
		if errors.As(err, &httpErr) {
			return res, hadPartial, usedHTTP1, err
		}
		if strings.HasPrefix(err.Error(), "读取流中断: ") {
			return res, hadPartial, usedHTTP1, err
		}
		return res, hadPartial, usedHTTP1, fmt.Errorf("读取流中断: %w", err)
	}
	// 干净 EOF 但没见到协议终止符 ⇒ 半截流不算成功。hadPartial 为 true 时
	// 半截 tool_calls 参数 / 半截正文会被当成合法结果落进 history，所以
	// 必须在返回前把它变成一个**可重试错误**，交给 Stream 的退避循环重发。
	if !res.Terminated {
		return res, hadPartial, usedHTTP1, errStreamUnterminated
	}
	return res, hadPartial, usedHTTP1, nil
}

type openaiChatCodec struct{}

func (openaiChatCodec) EndpointURL(baseURL string) string {
	base := strings.TrimRight(strings.TrimSpace(baseURL), "/")
	if strings.HasSuffix(base, "/chat/completions") {
		return base
	}
	return base + "/chat/completions"
}

func (openaiChatCodec) SetHeaders(req *http.Request, cfg llmConfig) {
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Authorization", "Bearer "+strings.TrimSpace(cfg.Key))
}

func normalizeToolCallArguments(raw string) string {
	trimmed := strings.TrimSpace(raw)
	if trimmed == "" {
		return "{}"
	}
	var obj map[string]any
	if err := json.Unmarshal([]byte(trimmed), &obj); err == nil && obj != nil {
		return raw
	}
	b, err := json.Marshal(map[string]string{"_invalid_json": raw})
	if err != nil {
		return "{}"
	}
	return string(b)
}

func sanitizeOpenAIChatMessages(msgs []chatMessage) []chatMessage {
	changed := false
	for _, m := range msgs {
		for _, tc := range m.ToolCalls {
			if normalizeToolCallArguments(tc.Function.Arguments) != tc.Function.Arguments {
				changed = true
				break
			}
		}
		if changed {
			break
		}
	}
	if !changed {
		return msgs
	}
	out := make([]chatMessage, len(msgs))
	copy(out, msgs)
	for i := range out {
		if len(out[i].ToolCalls) == 0 {
			continue
		}
		var tcCopy []apiToolCall
		for j, tc := range out[i].ToolCalls {
			norm := normalizeToolCallArguments(tc.Function.Arguments)
			if norm == tc.Function.Arguments {
				continue
			}
			if tcCopy == nil {
				tcCopy = make([]apiToolCall, len(out[i].ToolCalls))
				copy(tcCopy, out[i].ToolCalls)
			}
			tcCopy[j].Function.Arguments = norm
		}
		if tcCopy != nil {
			out[i].ToolCalls = tcCopy
		}
	}
	return out
}

type openaiChatWireMsg struct {
	Role             string        `json:"role"`
	Content          string        `json:"content"`
	ReasoningContent string        `json:"reasoning_content,omitempty"`
	ToolCalls        []apiToolCall `json:"tool_calls,omitempty"`
	ToolCallID       string        `json:"tool_call_id,omitempty"`
}

func toOpenAIChatWireMsg(m chatMessage) openaiChatWireMsg {
	wm := openaiChatWireMsg{
		Role:       m.Role,
		Content:    m.Content,
		ToolCalls:  m.ToolCalls,
		ToolCallID: m.ToolCallID,
	}
	if m.Role == "assistant" && len(m.ToolCalls) > 0 && m.ReasoningContent != "" {
		wm.ReasoningContent = m.ReasoningContent
	}
	return wm
}

func (openaiChatCodec) BuildPayload(cfg llmConfig, msgs []chatMessage, tools []toolDef) ([]byte, error) {
	msgs = sanitizeOpenAIChatMessages(msgs)
	hasImages := false
	for _, m := range msgs {
		if len(m.Images) > 0 {
			hasImages = true
			break
		}
	}
	var payloadMsgs any
	if !hasImages {
		wireMsgs := make([]openaiChatWireMsg, len(msgs))
		for i, m := range msgs {
			wireMsgs[i] = toOpenAIChatWireMsg(m)
		}
		payloadMsgs = wireMsgs
	} else {
		wireMsgs := make([]any, 0, len(msgs)+2)
		var pendingToolImages []chatImage
		makeImagePart := func(img chatImage) map[string]any {
			iu := map[string]any{"url": img.DataURL()}
			if img.Detail != "" {
				iu["detail"] = img.Detail
			}
			return map[string]any{
				"type":      "image_url",
				"image_url": iu,
			}
		}
		flushToolImages := func() {
			if len(pendingToolImages) == 0 {
				return
			}
			parts := make([]any, 0, 1+len(pendingToolImages))
			parts = append(parts, map[string]any{
				"type": "text",
				"text": "以下是上述工具调用返回的图片：",
			})
			for _, img := range pendingToolImages {
				parts = append(parts, makeImagePart(img))
			}
			wireMsgs = append(wireMsgs, map[string]any{
				"role":    "user",
				"content": parts,
			})
			pendingToolImages = nil
		}
		for _, m := range msgs {
			if m.Role == "tool" {
				wireMsgs = append(wireMsgs, openaiChatWireMsg{
					Role:       "tool",
					Content:    m.Content,
					ToolCallID: m.ToolCallID,
				})
				if len(m.Images) > 0 {
					pendingToolImages = append(pendingToolImages, m.Images...)
				}
				continue
			}
			flushToolImages()
			if m.Role == "user" && len(m.Images) > 0 {
				parts := make([]any, 0, 1+len(m.Images))
				if m.Content != "" {
					parts = append(parts, map[string]any{"type": "text", "text": m.Content})
				}
				for _, img := range m.Images {
					parts = append(parts, makeImagePart(img))
				}
				wireMsgs = append(wireMsgs, map[string]any{
					"role":    "user",
					"content": parts,
				})
				continue
			}
			wireMsgs = append(wireMsgs, toOpenAIChatWireMsg(m))
		}
		flushToolImages()
		payloadMsgs = wireMsgs
	}

	body := map[string]any{
		"model":    cfg.Model,
		"messages": payloadMsgs,
	}
	if cfg.MaxOutput > 0 {
		body["max_tokens"] = cfg.MaxOutput
	}
	applyThinkingParams(body, cfg.ThinkingStyle, cfg.ThinkingEffort)
	if len(tools) > 0 {
		// tools 上交前套 OpenAI 兼容协议的包装层（toolEnvelope）。
		enveloped := make([]toolEnvelope, len(tools))
		for i, td := range tools {
			if td.Parameters == nil {
				td.Parameters = map[string]any{"type": "object", "properties": map[string]any{}, "required": []string{}}
			}
			enveloped[i] = toolEnvelope{Type: "function", Function: td}
		}
		body["tools"] = enveloped
		// 模型自己决定是否用工具（P3 纪律：core 不做策略）
		body["tool_choice"] = "auto"
	}
	body["stream"] = true
	body["stream_options"] = map[string]any{
		"include_usage": true, // 末尾块带 usage（真值纪律：不用就不用，不估）
	}
	return json.Marshal(body)
}

func isTruncatedFinishReason(reason string) bool {
	switch strings.ToLower(strings.TrimSpace(reason)) {
	case "length", "max_tokens", "max_output_tokens", "incomplete", "pause_turn":
		return true
	default:
		return false
	}
}

func (openaiChatCodec) ParseSSE(ctx context.Context, r io.Reader,
	onDelta func(content, reasoning string), log func(string, ...any)) (*llmStreamResult, bool, error) {

	agg := map[int]*aggregatedCall{} // tool_calls 按 index 聚合
	order := []int{}                 // index 首现顺序（保证返回列表稳定）
	var usage *chatUsage
	var hadPartial bool
	var finishReason string
	terminated := false // 见到 [DONE] 或 finish_reason 才算完整收尾（见 errStreamUnterminated）

	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 0, 64*1024), 4*1024*1024)
	for sc.Scan() {
		if ctx.Err() != nil {
			return &llmStreamResult{Usage: usage}, hadPartial, ctx.Err()
		}
		line := strings.TrimSpace(sc.Text())
		if !strings.HasPrefix(line, "data:") {
			continue // 空行 / 注释 / 非 data 字段
		}
		data := strings.TrimSpace(strings.TrimPrefix(line, "data:"))
		if data == "[DONE]" {
			terminated = true
			break
		}
		var chunk streamChunk
		if err := json.Unmarshal([]byte(data), &chunk); err != nil {
			if log != nil {
				log("跳过无法解析的 SSE 块: %v", err)
			}
			continue
		}
		if chunk.Usage != nil {
			usage = chunk.Usage // 取最后一次非空（= 累计值）
		}
		if len(chunk.Choices) == 0 {
			continue
		}
		d := chunk.Choices[0].Delta
		reasoning := d.Reasoning
		if reasoning == "" {
			reasoning = d.ReasoningAlt
		}
		if d.Content != "" || reasoning != "" {
			hadPartial = true
			if onDelta != nil {
				onDelta(d.Content, reasoning)
			}
		}
		if len(d.ToolCalls) > 0 {
			hadPartial = true
		}
		for _, tc := range d.ToolCalls {
			a, ok := agg[tc.Index]
			if !ok {
				a = &aggregatedCall{}
				agg[tc.Index] = a
				order = append(order, tc.Index)
			}
			if tc.ID != "" {
				a.ID = tc.ID
			}
			if tc.Function.Name != "" {
				a.Name += tc.Function.Name // name 也可能分片
			}
			a.Arguments += tc.Function.Arguments
		}
		if chunk.Choices[0].Finish != "" {
			// finish_reason 出现不代表流结束（后面还有 usage 块），
			// 记录但继续读到 [DONE] / EOF。★ 它也是完整的完成信号：
			// 部分老网关不发 [DONE]，只有 finish_reason 收尾。
			finishReason = chunk.Choices[0].Finish
			terminated = true
			continue
		}
	}
	if err := sc.Err(); err != nil {
		return &llmStreamResult{Usage: usage, FinishReason: finishReason}, hadPartial, err
	}
	calls := make([]aggregatedCall, 0, len(order))
	for _, i := range order {
		calls = append(calls, *agg[i])
	}
	return &llmStreamResult{Calls: calls, Usage: usage, FinishReason: finishReason, Terminated: terminated}, hadPartial, nil
}

// streamChunk = SSE data 行的解析目标（只取需要的字段）。
type streamChunk struct {
	Choices []struct {
		Delta struct {
			Content   string        `json:"content"`
			Reasoning string        `json:"reasoning_content"`
			// 有些端点用 `reasoning` 而非 `reasoning_content`——两个字段都试。
			ReasoningAlt string       `json:"reasoning"`
			ToolCalls    []toolDelta0 `json:"tool_calls"`
		} `json:"delta"`
		Finish string `json:"finish_reason"`
	} `json:"choices"`
	Usage *chatUsage `json:"usage"`
}

type toolDelta0 struct {
	Index    int    `json:"index"`
	ID       string `json:"id"`
	Function struct {
		Name      string `json:"name"`
		Arguments string `json:"arguments"`
	} `json:"function"`
}

// applyThinkingParams：按用户配置的思考协议风格与强度写入请求体。
// style 或 effort 任一为空（或 effort=="default"）时不写字段，完全交由端点默认。
func applyThinkingParams(body map[string]any, style, effort string) {
	style = strings.TrimSpace(strings.ToLower(style))
	effort = strings.TrimSpace(effort)
	if style == "" || effort == "" || strings.EqualFold(effort, "default") {
		return
	}
	effLower := strings.ToLower(effort)
	isOff := effLower == "off" || effLower == "none" || effLower == "disabled" ||
		effLower == "false" || effLower == "0"
	switch style {
	case "reasoning_effort":
		val := effort
		if effLower == "off" {
			val = "none"
		} else if effLower == "on" {
			val = "medium"
		}
		body["reasoning_effort"] = val
	case "thinking":
		if isOff {
			body["thinking"] = map[string]any{"type": "disabled"}
		} else {
			body["thinking"] = map[string]any{"type": "enabled"}
		}
	case "enable_thinking":
		body["enable_thinking"] = !isOff
	}
}

func isValidChatThinkingStyle(style string) bool {
	switch strings.ToLower(strings.TrimSpace(style)) {
	case "reasoning_effort", "thinking", "enable_thinking":
		return true
	default:
		return false
	}
}

func effectiveThinkingAck(apiFormat, style, effort string) (effStyle, effEffort string) {
	norm, err := normalizeAPIFormat(apiFormat)
	if err != nil {
		norm = llmAPIFormatOpenAIChat
	}
	effort = strings.TrimSpace(effort)
	if strings.EqualFold(effort, "default") {
		effort = ""
	}
	switch norm {
	case llmAPIFormatAnthropic, llmAPIFormatOpenAIResponses:
		return "", effort
	default:
		style = strings.ToLower(strings.TrimSpace(style))
		if !isValidChatThinkingStyle(style) {
			return "", ""
		}
		return style, effort
	}
}

func effectiveMaxOutput(cfg llmConfig) int {
	if norm, err := normalizeAPIFormat(cfg.APIFormat); err == nil && norm == llmAPIFormatAnthropic {
		return effectiveAnthropicMaxTokens(cfg)
	}
	return cfg.MaxOutput
}

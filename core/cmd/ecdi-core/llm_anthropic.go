package main

import (
	"bufio"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"strconv"
	"strings"
)

const (
	anthropicDefaultMaxTokens = 8192
	anthropicAPIVersion       = "2023-06-01"
)

type anthropicCodec struct{}

func (anthropicCodec) EndpointURL(baseURL string) string {
	base := strings.TrimRight(strings.TrimSpace(baseURL), "/")
	if strings.HasSuffix(base, "/messages") {
		return base
	}
	if strings.HasSuffix(base, "/v1") {
		return base + "/messages"
	}
	return base + "/v1/messages"
}

func (anthropicCodec) SetHeaders(req *http.Request, cfg llmConfig) {
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("x-api-key", strings.TrimSpace(cfg.Key))
	req.Header.Set("anthropic-version", anthropicAPIVersion)
}

type anthropicMsg struct {
	Role    string `json:"role"`
	Content []any  `json:"content"`
}

func (anthropicCodec) BuildPayload(cfg llmConfig, msgs []chatMessage, tools []toolDef) ([]byte, error) {
	var sysParts []string
	outMsgs := make([]anthropicMsg, 0, len(msgs))
	appendBlock := func(role string, block any) {
		if n := len(outMsgs); n > 0 && outMsgs[n-1].Role == role {
			outMsgs[n-1].Content = append(outMsgs[n-1].Content, block)
			return
		}
		outMsgs = append(outMsgs, anthropicMsg{Role: role, Content: []any{block}})
	}

	for _, m := range msgs {
		switch m.Role {
		case "system":
			if strings.TrimSpace(m.Content) != "" {
				sysParts = append(sysParts, m.Content)
			}
		case "user":
			if m.Content != "" {
				appendBlock("user", map[string]any{
					"type": "text",
					"text": m.Content,
				})
			} else if len(m.Images) == 0 {
				appendBlock("user", map[string]any{
					"type": "text",
					"text": " ",
				})
			}
			for _, img := range m.Images {
				appendBlock("user", map[string]any{
					"type": "image",
					"source": map[string]any{
						"type":       "base64",
						"media_type": img.MIMEType,
						"data":       img.Base64Data,
					},
				})
			}
		case "tool":
			var trContent any = m.Content
			if len(m.Images) > 0 {
				blocks := make([]any, 0, 1+len(m.Images))
				if m.Content != "" {
					blocks = append(blocks, map[string]any{
						"type": "text",
						"text": m.Content,
					})
				}
				for _, img := range m.Images {
					blocks = append(blocks, map[string]any{
						"type": "image",
						"source": map[string]any{
							"type":       "base64",
							"media_type": img.MIMEType,
							"data":       img.Base64Data,
						},
					})
				}
				trContent = blocks
			}
			appendBlock("user", map[string]any{
				"type":        "tool_result",
				"tool_use_id": m.ToolCallID,
				"content":     trContent,
			})
		case "assistant":
			blocks := make([]any, 0, 2+len(m.RedactedThinking)+len(m.ToolCalls))
			if m.ReasoningContent != "" && m.ReasoningSignature != "" {
				blocks = append(blocks, map[string]any{
					"type":      "thinking",
					"thinking":  m.ReasoningContent,
					"signature": m.ReasoningSignature,
				})
			}
			for _, red := range m.RedactedThinking {
				if red != "" {
					blocks = append(blocks, map[string]any{
						"type": "redacted_thinking",
						"data": red,
					})
				}
			}
			if m.Content != "" {
				blocks = append(blocks, map[string]any{
					"type": "text",
					"text": m.Content,
				})
			}
			for _, tc := range m.ToolCalls {
				inputObj := map[string]any{}
				if raw := strings.TrimSpace(tc.Function.Arguments); raw != "" {
					var parsed map[string]any
					if err := json.Unmarshal([]byte(raw), &parsed); err == nil && parsed != nil {
						inputObj = parsed
					} else {
						inputObj = map[string]any{"_invalid_json": tc.Function.Arguments}
					}
				}
				blocks = append(blocks, map[string]any{
					"type":  "tool_use",
					"id":    tc.ID,
					"name":  tc.Function.Name,
					"input": inputObj,
				})
			}
			for _, b := range blocks {
				appendBlock("assistant", b)
			}
		}
	}

	maxTokens := cfg.MaxOutput
	hasExplicitMax := maxTokens > 0
	if !hasExplicitMax {
		maxTokens = anthropicDefaultMaxTokens
	}

	body := map[string]any{
		"model":    cfg.Model,
		"messages": outMsgs,
		"stream":   true,
	}
	if len(sysParts) > 0 {
		body["system"] = strings.Join(sysParts, "\n\n")
	}
	maxTokens = applyAnthropicThinkingParams(body, cfg.ThinkingEffort, maxTokens, hasExplicitMax)
	body["max_tokens"] = maxTokens

	if len(tools) > 0 {
		atools := make([]map[string]any, 0, len(tools))
		for _, td := range tools {
			schema := td.Parameters
			if schema == nil {
				schema = map[string]any{"type": "object", "properties": map[string]any{}, "required": []string{}}
			}
			atools = append(atools, map[string]any{
				"name":         td.Name,
				"description":  td.Description,
				"input_schema": schema,
			})
		}
		body["tools"] = atools
		body["tool_choice"] = map[string]any{"type": "auto"}
	}
	return json.Marshal(body)
}

func effectiveAnthropicMaxTokens(cfg llmConfig) int {
	maxTokens := cfg.MaxOutput
	hasExplicitMax := maxTokens > 0
	if !hasExplicitMax {
		maxTokens = anthropicDefaultMaxTokens
	}
	return applyAnthropicThinkingParams(map[string]any{}, cfg.ThinkingEffort, maxTokens, hasExplicitMax)
}

func applyAnthropicThinkingParams(body map[string]any, effort string, maxTokens int, hasExplicitMax bool) int {
	effort = strings.TrimSpace(effort)
	if effort == "" || strings.EqualFold(effort, "default") {
		return maxTokens
	}
	effLower := strings.ToLower(effort)
	if effLower == "off" || effLower == "none" || effLower == "disabled" ||
		effLower == "false" || effLower == "0" {
		body["thinking"] = map[string]any{"type": "disabled"}
		return maxTokens
	}

	budget := 10240
	switch effLower {
	case "low":
		budget = 4096
	case "medium", "on":
		budget = 10240
	case "high":
		budget = 24576
	default:
		if n, err := strconv.Atoi(effort); err == nil && n > 0 {
			budget = n
			if budget < 1024 {
				budget = 1024
			}
		}
	}

	if !hasExplicitMax {
		if budget+4096 > maxTokens {
			maxTokens = budget + 4096
		}
	} else if budget >= maxTokens {
		if maxTokens > 2048 {
			budget = maxTokens - 1024
		} else {
			maxTokens = budget + 1024
		}
	}

	body["thinking"] = map[string]any{
		"type":          "enabled",
		"budget_tokens": budget,
	}
	return maxTokens
}

func (anthropicCodec) ParseSSE(ctx context.Context, r io.Reader,
	onDelta func(content, reasoning string), log func(string, ...any)) (*llmStreamResult, bool, error) {

	type anthCall struct {
		call      aggregatedCall
		initInput string
	}
	callsByIdx := map[int]*anthCall{}
	order := []int{}

	var usage *chatUsage
	var hadPartial bool
	var lastEvent string
	var finishReason string
	var sigBuilder strings.Builder
	var redacted []string
	terminated := false // 见到 message_stop（或 [DONE]）才算完整收尾
	// ★ 子 protocol 口径修正（A2）：message_start 的 prompt 用量已含 cache 三项，
	//   message_delta 只带 output_tokens；但若网关在 delta 里又回 input_tokens，
	//   不能直接覆盖（会把 cache_creation/cache_read 抹掉）。分量单独存。
	var cacheCreationTokens, cacheReadTokens int

	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 0, 64*1024), 4*1024*1024)
	for sc.Scan() {
		if ctx.Err() != nil {
			return &llmStreamResult{Usage: usage, ReasoningSignature: sigBuilder.String(), RedactedThinking: redacted}, hadPartial, ctx.Err()
		}
		line := strings.TrimSpace(sc.Text())
		if line == "" {
			lastEvent = ""
			continue
		}
		if strings.HasPrefix(line, "event:") {
			lastEvent = strings.TrimSpace(strings.TrimPrefix(line, "event:"))
			continue
		}
		if !strings.HasPrefix(line, "data:") {
			continue
		}
		data := strings.TrimSpace(strings.TrimPrefix(line, "data:"))
		if data == "[DONE]" {
			terminated = true
			break
		}

		var ev struct {
			Type    string `json:"type"`
			Index   int    `json:"index"`
			Message *struct {
				Usage *struct {
					InputTokens              int `json:"input_tokens"`
					OutputTokens             int `json:"output_tokens"`
					CacheCreationInputTokens int `json:"cache_creation_input_tokens"`
					CacheReadInputTokens     int `json:"cache_read_input_tokens"`
				} `json:"usage"`
			} `json:"message"`
			ContentBlock *struct {
				Type     string         `json:"type"`
				ID       string         `json:"id"`
				Name     string         `json:"name"`
				Text     string         `json:"text"`
				Thinking string         `json:"thinking"`
				Data     string         `json:"data"`
				Input    map[string]any `json:"input"`
			} `json:"content_block"`
			Delta *struct {
				Type        string `json:"type"`
				Text        string `json:"text"`
				Thinking    string `json:"thinking"`
				Signature   string `json:"signature"`
				PartialJSON string `json:"partial_json"`
				StopReason  string `json:"stop_reason"`
			} `json:"delta"`
			Usage *struct {
				InputTokens  int `json:"input_tokens"`
				OutputTokens int `json:"output_tokens"`
			} `json:"usage"`
			Error *struct {
				Type    string `json:"type"`
				Message string `json:"message"`
			} `json:"error"`
		}
		if err := json.Unmarshal([]byte(data), &ev); err != nil {
			if log != nil {
				log("跳过无法解析的 Anthropic SSE 块: %v", err)
			}
			continue
		}
		evType := ev.Type
		if evType == "" {
			evType = lastEvent
		}

		switch evType {
		case "ping":
			continue
		case "message_start":
			if ev.Message != nil && ev.Message.Usage != nil {
				u := ev.Message.Usage
				cacheCreationTokens = u.CacheCreationInputTokens
				cacheReadTokens = u.CacheReadInputTokens
				usage = &chatUsage{
					PromptTokens:     u.InputTokens + u.CacheCreationInputTokens + u.CacheReadInputTokens,
					CompletionTokens: u.OutputTokens,
				}
			}
		case "content_block_start":
			if ev.ContentBlock == nil {
				continue
			}
			cb := ev.ContentBlock
			switch cb.Type {
			case "tool_use":
				hadPartial = true
				var initJSON string
				if len(cb.Input) > 0 {
					if raw, err := json.Marshal(cb.Input); err == nil {
						initJSON = string(raw)
					}
				}
				ac := &anthCall{
					call: aggregatedCall{
						ID:   cb.ID,
						Name: cb.Name,
					},
					initInput: initJSON,
				}
				callsByIdx[ev.Index] = ac
				order = append(order, ev.Index)
			case "redacted_thinking":
				if cb.Data != "" {
					hadPartial = true
					redacted = append(redacted, cb.Data)
				}
			case "text":
				if cb.Text != "" {
					hadPartial = true
					if onDelta != nil {
						onDelta(cb.Text, "")
					}
				}
			case "thinking":
				if cb.Thinking != "" {
					hadPartial = true
					if onDelta != nil {
						onDelta("", cb.Thinking)
					}
				}
			}
		case "content_block_delta":
			if ev.Delta == nil {
				continue
			}
			d := ev.Delta
			switch d.Type {
			case "text_delta":
				if d.Text != "" {
					hadPartial = true
					if onDelta != nil {
						onDelta(d.Text, "")
					}
				}
			case "thinking_delta":
				if d.Thinking != "" {
					hadPartial = true
					if onDelta != nil {
						onDelta("", d.Thinking)
					}
				}
			case "signature_delta":
				sigBuilder.WriteString(d.Signature)
			case "input_json_delta":
				if ac, ok := callsByIdx[ev.Index]; ok {
					hadPartial = true
					ac.call.Arguments += d.PartialJSON
				}
			}
		case "message_delta":
			if ev.Delta != nil && ev.Delta.StopReason != "" {
				finishReason = ev.Delta.StopReason
			}
			if ev.Usage != nil {
				if usage == nil {
					usage = &chatUsage{}
				}
				// ★ 取 max，绝不覆盖成更小的值：context 百分比虚低会让
				//   ensureContextBudget 的压缩/硬顶判据跟着偏。
				if p := ev.Usage.InputTokens + cacheCreationTokens + cacheReadTokens; p > usage.PromptTokens {
					usage.PromptTokens = p
				}
				if ev.Usage.OutputTokens > usage.CompletionTokens {
					usage.CompletionTokens = ev.Usage.OutputTokens
				}
			}
		case "message_stop":
			terminated = true
			goto done
		case "error":
			errType := ""
			errMsg := ""
			if ev.Error != nil {
				errType = ev.Error.Type
				errMsg = ev.Error.Message
			}
			return &llmStreamResult{
				Usage:              usage,
				ReasoningSignature: sigBuilder.String(),
				RedactedThinking:   redacted,
				Terminated:         terminated,
			}, hadPartial, anthropicStreamError(errType, errMsg)
		}
	}
done:
	if err := sc.Err(); err != nil {
		return &llmStreamResult{
			Usage:              usage,
			ReasoningSignature: sigBuilder.String(),
			RedactedThinking:   redacted,
			Terminated:         terminated,
		}, hadPartial, err
	}

	calls := make([]aggregatedCall, 0, len(order))
	for _, idx := range order {
		ac := callsByIdx[idx]
		if strings.TrimSpace(ac.call.Arguments) == "" {
			if ac.initInput != "" {
				ac.call.Arguments = ac.initInput
			} else {
				ac.call.Arguments = "{}"
			}
		}
		calls = append(calls, ac.call)
	}
	return &llmStreamResult{
		Calls:              calls,
		Usage:              usage,
		FinishReason:       finishReason,
		ReasoningSignature: sigBuilder.String(),
		RedactedThinking:   redacted,
		Terminated:         terminated,
	}, hadPartial, nil
}

func anthropicStreamError(errType, msg string) error {
	t := strings.ToLower(strings.TrimSpace(errType))
	full := strings.TrimSpace(msg)
	if full == "" {
		full = t
	}
	switch t {
	case "overloaded_error":
		return &llmHTTPError{statusCode: 529, status: "529 Overloaded", body: full}
	case "rate_limit_error":
		return &llmHTTPError{statusCode: http.StatusTooManyRequests, status: "429 Too Many Requests", body: full}
	case "api_error":
		return &llmHTTPError{statusCode: http.StatusInternalServerError, status: "500 Internal Server Error", body: full}
	default:
		return fmt.Errorf("Anthropic API 错误 (%s): %s", errType, full)
	}
}

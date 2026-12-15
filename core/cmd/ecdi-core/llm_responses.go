package main

import (
	"bufio"
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"strings"
)

type openaiResponsesCodec struct{}

func (openaiResponsesCodec) EndpointURL(baseURL string) string {
	base := strings.TrimRight(strings.TrimSpace(baseURL), "/")
	if strings.HasSuffix(base, "/responses") {
		return base
	}
	return base + "/responses"
}

func (openaiResponsesCodec) SetHeaders(req *http.Request, cfg llmConfig) {
	req.Header.Set("Content-Type", "application/json")
	req.Header.Set("Authorization", "Bearer "+strings.TrimSpace(cfg.Key))
}

func (openaiResponsesCodec) BuildPayload(cfg llmConfig, msgs []chatMessage, tools []toolDef) ([]byte, error) {
	var sysParts []string
	input := make([]any, 0, len(msgs))
	for _, m := range msgs {
		switch m.Role {
		case "system":
			if strings.TrimSpace(m.Content) != "" {
				sysParts = append(sysParts, m.Content)
			}
		case "user":
			parts := make([]map[string]any, 0, 1+len(m.Images))
			if m.Content != "" || len(m.Images) == 0 {
				parts = append(parts, map[string]any{"type": "input_text", "text": m.Content})
			}
			for _, img := range m.Images {
				part := map[string]any{
					"type":      "input_image",
					"image_url": img.DataURL(),
				}
				if img.Detail != "" {
					part["detail"] = img.Detail
				}
				parts = append(parts, part)
			}
			input = append(input, map[string]any{
				"type":    "message",
				"role":    "user",
				"content": parts,
			})
		case "assistant":
			if m.Content != "" {
				input = append(input, map[string]any{
					"type": "message",
					"role": "assistant",
					"content": []map[string]any{
						{"type": "output_text", "text": m.Content},
					},
				})
			}
			for _, tc := range m.ToolCalls {
				args := normalizeToolCallArguments(tc.Function.Arguments)
				input = append(input, map[string]any{
					"type":      "function_call",
					"call_id":   tc.ID,
					"name":      tc.Function.Name,
					"arguments": args,
				})
			}
		case "tool":
			var outVal any = m.Content
			if len(m.Images) > 0 {
				parts := make([]map[string]any, 0, 1+len(m.Images))
				if m.Content != "" {
					parts = append(parts, map[string]any{"type": "input_text", "text": m.Content})
				}
				for _, img := range m.Images {
					part := map[string]any{
						"type":      "input_image",
						"image_url": img.DataURL(),
					}
					if img.Detail != "" {
						part["detail"] = img.Detail
					}
					parts = append(parts, part)
				}
				outVal = parts
			}
			input = append(input, map[string]any{
				"type":    "function_call_output",
				"call_id": m.ToolCallID,
				"output":  outVal,
			})
		}
	}

	body := map[string]any{
		"model":  cfg.Model,
		"input":  input,
		"stream": true,
		"store":  false,
	}
	if len(sysParts) > 0 {
		body["instructions"] = strings.Join(sysParts, "\n\n")
	}
	if cfg.MaxOutput > 0 {
		body["max_output_tokens"] = cfg.MaxOutput
	}
	applyResponsesThinkingParams(body, cfg.ThinkingEffort)
	if len(tools) > 0 {
		flat := make([]map[string]any, 0, len(tools))
		for _, td := range tools {
			params := td.Parameters
			if params == nil {
				params = map[string]any{"type": "object", "properties": map[string]any{}, "required": []string{}}
			}
			flat = append(flat, map[string]any{
				"type":        "function",
				"name":        td.Name,
				"description": td.Description,
				"parameters":  params,
			})
		}
		body["tools"] = flat
		body["tool_choice"] = "auto"
	}
	return json.Marshal(body)
}

func applyResponsesThinkingParams(body map[string]any, effort string) {
	effort = strings.TrimSpace(effort)
	if effort == "" || strings.EqualFold(effort, "default") {
		return
	}
	effLower := strings.ToLower(effort)
	if effLower == "off" || effLower == "none" || effLower == "disabled" ||
		effLower == "false" || effLower == "0" {
		body["reasoning"] = map[string]any{"effort": "none"}
		return
	}
	if effLower == "on" {
		effort = "medium"
	}
	body["reasoning"] = map[string]any{
		"effort":  effort,
		"summary": "auto",
	}
}

func (openaiResponsesCodec) ParseSSE(ctx context.Context, r io.Reader,
	onDelta func(content, reasoning string), log func(string, ...any)) (*llmStreamResult, bool, error) {

	type respCall struct {
		itemID string
		idx    int
		call   aggregatedCall
	}
	byItemID := map[string]*respCall{}
	byIndex := map[int]*respCall{}
	order := []*respCall{}

	ensureCall := func(idx int, itemID, callID, name string) *respCall {
		var rc *respCall
		if itemID != "" {
			rc = byItemID[itemID]
		}
		if rc == nil && idx >= 0 {
			rc = byIndex[idx]
		}
		if rc == nil {
			rc = &respCall{itemID: itemID, idx: idx}
			order = append(order, rc)
		}
		if itemID != "" {
			rc.itemID = itemID
			byItemID[itemID] = rc
		}
		if idx >= 0 {
			rc.idx = idx
			byIndex[idx] = rc
		}
		if callID != "" {
			rc.call.ID = callID
		} else if rc.call.ID == "" && itemID != "" {
			rc.call.ID = itemID
		}
		if name != "" {
			rc.call.Name = name
		}
		return rc
	}

	var usage *chatUsage
	var hadPartial bool
	var lastEvent string
	var finishReason string
	terminated := false // 见到 response.completed/incomplete/failed 才算正格收尾

	sc := bufio.NewScanner(r)
	sc.Buffer(make([]byte, 0, 64*1024), 4*1024*1024)
	for sc.Scan() {
		if ctx.Err() != nil {
			return &llmStreamResult{Usage: usage}, hadPartial, ctx.Err()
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
			break
		}

		var ev struct {
			Type        string `json:"type"`
			Delta       string `json:"delta"`
			Arguments   string `json:"arguments"`
			Name        string `json:"name"`
			ItemID      string `json:"item_id"`
			OutputIndex int    `json:"output_index"`
			Item        *struct {
				Type      string `json:"type"`
				ID        string `json:"id"`
				CallID    string `json:"call_id"`
				Name      string `json:"name"`
				Arguments string `json:"arguments"`
			} `json:"item"`
			Response *struct {
				Error *struct {
					Code    string `json:"code"`
					Type    string `json:"type"`
					Message string `json:"message"`
				} `json:"error"`
				IncompleteDetails *struct {
					Reason string `json:"reason"`
				} `json:"incomplete_details"`
				Usage *struct {
					InputTokens  int `json:"input_tokens"`
					OutputTokens int `json:"output_tokens"`
				} `json:"usage"`
				Output []struct {
					Type      string `json:"type"`
					ID        string `json:"id"`
					CallID    string `json:"call_id"`
					Name      string `json:"name"`
					Arguments string `json:"arguments"`
				} `json:"output"`
			} `json:"response"`
			Error *struct {
				Code    string `json:"code"`
				Type    string `json:"type"`
				Message string `json:"message"`
			} `json:"error"`
		}
		if err := json.Unmarshal([]byte(data), &ev); err != nil {
			if log != nil {
				log("跳过无法解析的 Responses SSE 块: %v", err)
			}
			continue
		}
		evType := ev.Type
		if evType == "" {
			evType = lastEvent
		}
		switch evType {
		case "response.output_text.delta":
			if ev.Delta != "" {
				hadPartial = true
				if onDelta != nil {
					onDelta(ev.Delta, "")
				}
			}
		case "response.reasoning_summary_text.delta", "response.reasoning_text.delta":
			if ev.Delta != "" {
				hadPartial = true
				if onDelta != nil {
					onDelta("", ev.Delta)
				}
			}
		case "response.output_item.added":
			if ev.Item != nil && ev.Item.Type == "function_call" {
				hadPartial = true
				rc := ensureCall(ev.OutputIndex, ev.Item.ID, ev.Item.CallID, ev.Item.Name)
				if ev.Item.Arguments != "" && rc.call.Arguments == "" {
					rc.call.Arguments = ev.Item.Arguments
				}
			}
		case "response.function_call_arguments.delta":
			hadPartial = true
			rc := ensureCall(ev.OutputIndex, ev.ItemID, "", ev.Name)
			rc.call.Arguments += ev.Delta
		case "response.function_call_arguments.done":
			rc := ensureCall(ev.OutputIndex, ev.ItemID, "", ev.Name)
			if rc.call.Arguments == "" && ev.Arguments != "" {
				rc.call.Arguments = ev.Arguments
			}
		case "response.output_item.done":
			if ev.Item != nil && ev.Item.Type == "function_call" {
				rc := ensureCall(ev.OutputIndex, ev.Item.ID, ev.Item.CallID, ev.Item.Name)
				if rc.call.Arguments == "" && ev.Item.Arguments != "" {
					rc.call.Arguments = ev.Item.Arguments
				}
			}
		case "response.completed", "response.incomplete":
			terminated = true
			if evType == "response.completed" {
				finishReason = "completed"
			} else {
				finishReason = "incomplete"
				if ev.Response != nil && ev.Response.IncompleteDetails != nil && ev.Response.IncompleteDetails.Reason != "" {
					finishReason = ev.Response.IncompleteDetails.Reason
				}
			}
			if ev.Response != nil {
				if ev.Response.Usage != nil {
					usage = &chatUsage{
						PromptTokens:     ev.Response.Usage.InputTokens,
						CompletionTokens: ev.Response.Usage.OutputTokens,
					}
				}
				if len(order) == 0 {
					for i, item := range ev.Response.Output {
						if item.Type == "function_call" {
							rc := ensureCall(i, item.ID, item.CallID, item.Name)
							rc.call.Arguments = item.Arguments
						}
					}
				}
			}
		case "response.failed", "error":
			terminated = true
			errObj := ev.Error
			if errObj == nil && ev.Response != nil {
				errObj = ev.Response.Error
			}
			if errObj != nil {
				return &llmStreamResult{Usage: usage}, hadPartial, responsesStreamError(errObj.Code, errObj.Type, errObj.Message)
			}
			return &llmStreamResult{Usage: usage}, hadPartial, fmt.Errorf("Responses API 返回错误")
		}
	}
	if err := sc.Err(); err != nil {
		return &llmStreamResult{Usage: usage, Terminated: terminated}, hadPartial, err
	}

	calls := make([]aggregatedCall, 0, len(order))
	for _, rc := range order {
		if strings.TrimSpace(rc.call.Arguments) == "" {
			rc.call.Arguments = "{}"
		}
		calls = append(calls, rc.call)
	}
	return &llmStreamResult{Calls: calls, Usage: usage, FinishReason: finishReason, Terminated: terminated}, hadPartial, nil
}

func responsesStreamError(code, typ, msg string) error {
	key := strings.ToLower(strings.TrimSpace(code + " " + typ))
	full := strings.TrimSpace(msg)
	if full == "" {
		full = strings.TrimSpace(code + " " + typ)
	}
	switch {
	case strings.Contains(key, "rate_limit"):
		return &llmHTTPError{statusCode: http.StatusTooManyRequests, status: "429 Too Many Requests", body: full}
	case strings.Contains(key, "overloaded"):
		return &llmHTTPError{statusCode: 529, status: "529 Overloaded", body: full}
	case strings.Contains(key, "server_error"):
		return &llmHTTPError{statusCode: http.StatusInternalServerError, status: "500 Internal Server Error", body: full}
	default:
		return fmt.Errorf("Responses API 错误: %s", full)
	}
}

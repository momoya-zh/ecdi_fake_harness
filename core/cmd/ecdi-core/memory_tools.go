package main

import (
	"fmt"
	"strings"

	"ecdi-fake-core/internal/memory"
)

func isMemoryReadTool(name string) bool {
	return name == "memory_search" || name == "memory_read"
}

func isMemoryWriteTool(name string) bool {
	return name == "memory_save" || name == "memory_delete"
}

func memoryToolDefs() []toolDef {
	str := func(desc string) map[string]any {
		return map[string]any{"type": "string", "description": desc}
	}
	strArr := func(desc string) map[string]any {
		return map[string]any{
			"type":        "array",
			"description": desc,
			"items":       map[string]any{"type": "string"},
		}
	}
	obj := func(props map[string]any, required ...string) map[string]any {
		if required == nil {
			required = []string{}
		}
		return map[string]any{"type": "object", "properties": props, "required": required}
	}
	return []toolDef{
		{
			Name:        "memory_search",
			Description: "在当前工作区的 .ecdi/memory/topics/*.md 中按关键词、类型或关联路径检索专题记忆（只读，不跨工作区）",
			Parameters: obj(map[string]any{
				"query": str("可选关键词（空格分隔多词，匹配 slug、摘要、路径与正文）"),
				"type":  str("可选类型过滤：preference | decision | pitfall | project_fact"),
				"path":  str("可选工作区相对路径或 glob，匹配专题的 paths 关联"),
			}),
		},
		{
			Name:        "memory_read",
			Description: "按 slug 读取当前工作区 .ecdi/memory/topics/<slug>.md 的完整专题记忆（只读；若 refs 关联文件已失效会标注待复核）",
			Parameters: obj(map[string]any{
				"slug": str("专题标识（1–64 位小写字母、数字、-、_）"),
			}, "slug"),
		},
		{
			Name:        "memory_save",
			Description: "保存或更新当前工作区的专题记忆（.ecdi/memory/topics/<slug>.md）并自动同步 MEMORY.md 索引。禁止记录密钥/凭据、一次性 todo 进度或可直接从代码读到的易失细节；禁止修改 AGENTS.md",
			Parameters: obj(map[string]any{
				"slug":    str("专题标识（1–64 位小写字母、数字、-、_，如 msvc-clean-build）"),
				"type":    str("记忆类型：preference（偏好）/ decision（决策）/ pitfall（踩坑）/ project_fact（项目事实）"),
				"summary": str("一句话摘要（写入 frontmatter 与 MEMORY.md 索引）"),
				"content": str("专题正文（Markdown）"),
				"paths":   strArr("可选：关联路径 glob 列表，如 [\"gui/src/*.h\"]"),
				"refs":    strArr("可选：用于过时校验的工作区相对文件路径列表"),
			}, "slug", "type", "summary", "content"),
		},
		{
			Name:        "memory_delete",
			Description: "删除当前工作区的一条专题记忆（.ecdi/memory/topics/<slug>.md）并同步更新 MEMORY.md 索引",
			Parameters: obj(map[string]any{
				"slug": str("要删除的专题标识"),
			}, "slug"),
		},
	}
}

func toStringSlice(v any) []string {
	arr, ok := v.([]any)
	if !ok {
		if ss, ok := v.([]string); ok {
			return ss
		}
		return nil
	}
	var out []string
	for _, item := range arr {
		if s, ok := item.(string); ok {
			if trimmed := strings.TrimSpace(s); trimmed != "" {
				out = append(out, trimmed)
			}
		}
	}
	return out
}

func executeMemoryTool(name string, args map[string]any, workspaceRoot string) toolResult {
	if strings.TrimSpace(workspaceRoot) == "" {
		return toolResult{OK: false, Output: "工作区未就绪，无法访问工作区记忆"}
	}
	switch name {
	case "memory_search":
		query, _ := args["query"].(string)
		topicType, _ := args["type"].(string)
		pathFilter, _ := args["path"].(string)
		hits, err := memory.SearchTopics(workspaceRoot, query, topicType, pathFilter)
		if err != nil {
			return toolResult{OK: false, Output: fmt.Sprintf("检索工作区记忆失败: %v", err)}
		}
		if len(hits) == 0 {
			return toolResult{OK: true, Output: "未找到匹配的工作区专题记忆。"}
		}
		var sb strings.Builder
		fmt.Fprintf(&sb, "共命中 %d 条工作区专题记忆：\n", len(hits))
		for _, h := range hits {
			line := fmt.Sprintf("- `%s` [%s]", h.Slug, h.Type)
			if h.Summary != "" {
				line += " " + h.Summary
			}
			if len(h.Paths) > 0 {
				line += " (paths: " + strings.Join(h.Paths, ", ") + ")"
			}
			if h.Updated != "" {
				line += " · updated " + h.Updated
			}
			if h.Stale {
				line += fmt.Sprintf(" [待复核: %s]", strings.Join(h.StaleRefs, ", "))
			}
			sb.WriteString(line + "\n")
		}
		return toolResult{OK: true, Output: strings.TrimSpace(sb.String())}

	case "memory_read":
		slug, _ := args["slug"].(string)
		entry, err := memory.ReadTopic(workspaceRoot, slug)
		if err != nil {
			return toolResult{OK: false, Output: fmt.Sprintf("读取专题记忆失败: %v", err)}
		}
		var sb strings.Builder
		fmt.Fprintf(&sb, "# %s (%s)\n", entry.Slug, entry.Type)
		if entry.Summary != "" {
			fmt.Fprintf(&sb, "摘要：%s\n", entry.Summary)
		}
		if len(entry.Paths) > 0 {
			fmt.Fprintf(&sb, "关联路径：%s\n", strings.Join(entry.Paths, ", "))
		}
		if entry.Updated != "" {
			fmt.Fprintf(&sb, "更新日期：%s\n", entry.Updated)
		}
		if entry.Stale {
			fmt.Fprintf(&sb, "[待复核] 以下关联文件已不存在或不可达：%s\n", strings.Join(entry.StaleRefs, ", "))
		}
		sb.WriteString("\n")
		sb.WriteString(entry.Body)
		return toolResult{OK: true, Output: strings.TrimSpace(sb.String())}

	case "memory_save":
		req := memory.SaveTopicReq{
			Slug:    toString(args["slug"]),
			Type:    toString(args["type"]),
			Summary: toString(args["summary"]),
			Content: toString(args["content"]),
			Paths:   toStringSlice(args["paths"]),
			Refs:    toStringSlice(args["refs"]),
		}
		res, err := memory.SaveTopic(workspaceRoot, req)
		if err != nil {
			return toolResult{OK: false, Output: fmt.Sprintf("保存专题记忆失败: %v", err)}
		}
		action := "更新"
		if res.Created {
			action = "新建"
		}
		return toolResult{
			OK:     true,
			Output: fmt.Sprintf("已%s工作区专题记忆 %s（同步更新 %s）", action, res.TopicRelPath, res.IndexRelPath),
		}

	case "memory_delete":
		slug := toString(args["slug"])
		res, err := memory.DeleteTopic(workspaceRoot, slug)
		if err != nil {
			return toolResult{OK: false, Output: fmt.Sprintf("删除专题记忆失败: %v", err)}
		}
		return toolResult{
			OK:     true,
			Output: fmt.Sprintf("已删除工作区专题记忆 %s（同步更新 %s）", res.TopicRelPath, res.IndexRelPath),
		}
	}
	return toolResult{OK: false, Output: "未知记忆工具: " + name}
}

func memoryAskPrompt(name string, args map[string]any) string {
	slug := strings.TrimSpace(toString(args["slug"]))
	switch name {
	case "memory_save":
		summary := strings.TrimSpace(toString(args["summary"]))
		return fmt.Sprintf("允许保存工作区记忆 topics/%s.md 吗？（%s）", slug, clipRunes(summary, 80))
	case "memory_delete":
		return fmt.Sprintf("允许删除工作区记忆 topics/%s.md 吗？", slug)
	default:
		return fmt.Sprintf("允许执行 %s 吗？", name)
	}
}

func memoryAskDetail(name string, args map[string]any, root string) map[string]any {
	switch name {
	case "memory_save":
		req := memory.SaveTopicReq{
			Slug:    toString(args["slug"]),
			Type:    toString(args["type"]),
			Summary: toString(args["summary"]),
			Content: toString(args["content"]),
			Paths:   toStringSlice(args["paths"]),
			Refs:    toStringSlice(args["refs"]),
		}
		topicRel, topicNew, _, _, err := memory.PreviewSaveTopic(root, req)
		if err != nil {
			return nil
		}
		return writeFileDetail(map[string]any{
			"path":    topicRel,
			"content": topicNew,
		}, root)
	case "memory_delete":
		slug := toString(args["slug"])
		topicRel, oldContent, err := memory.PreviewDeleteTopic(root, slug)
		if err != nil {
			return nil
		}
		d := map[string]any{"tool": "write_file", "path": topicRel}
		if body := unifiedDiff(oldContent, ""); body != "" {
			d["diff"] = fmt.Sprintf("--- a/%s\n+++ /dev/null\n%s", topicRel, body)
		} else {
			d["diff"] = "（删除空文件）"
		}
		return d
	}
	return nil
}

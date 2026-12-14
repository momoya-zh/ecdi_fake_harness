package memory

import (
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

const (
	// MemoryLimitRatio：常驻记忆总字节（折算 token）上限 = contextLimit 的 10%
	MemoryLimitRatio = 0.10
	// BytesPerToken：通用折算率（1 token ≈ 4 字节）
	BytesPerToken = 4

	IndexStartMarker = "<!-- ecdi:memory-index:start -->"
	IndexEndMarker   = "<!-- ecdi:memory-index:end -->"
)

// FileItem 表示一个参与加载或索引的记忆文件元数据与内容。
type FileItem struct {
	Name       string   `json:"name"`                  // 显示名，如 "AGENTS.md"、"MEMORY.md"、"topics/build.md"
	RelPath    string   `json:"rel_path,omitempty"`    // 相对工作区路径，如 ".ecdi/memory/MEMORY.md"
	Path       string   `json:"-"`                     // 磁盘绝对路径
	Source     string   `json:"source"`                // "repo" 或 "workspace"
	Kind       string   `json:"kind,omitempty"`        // "repo" | "index" | "legacy" | "topic"
	ReadOnly   bool     `json:"readonly,omitempty"`    // AGENTS.md 为 true
	Type       string   `json:"type,omitempty"`        // preference | decision | pitfall | project_fact
	Summary    string   `json:"summary,omitempty"`     // 专题摘要
	Paths      []string `json:"paths,omitempty"`       // 关联路径 glob
	Refs       []string `json:"refs,omitempty"`        // 关联文件（用于过时校验）
	Updated    string   `json:"updated,omitempty"`     // 更新日期
	Stale      bool     `json:"stale,omitempty"`       // 是否存在失效 refs
	StaleRefs  []string `json:"stale_refs,omitempty"`  // 失效的 ref 列表
	Bytes      int64    `json:"bytes"`                 // 文件字节数
	Tokens     int      `json:"tokens"`                // 折算 token 数
	Content    string   `json:"-"`                     // 文件内容（仅给模型吃，不进 hello/JSON）
	Skipped    bool     `json:"skipped"`               // 是否因超限等原因被跳过
	SkipReason string   `json:"skip_reason,omitempty"` // 跳过原因
}

// MemoryResult 记忆加载与格式化结算结果。
type MemoryResult struct {
	Files        []FileItem // 全部文件（AGENTS.md -> MEMORY.md -> legacy -> topics，含被跳过项）
	LoadedFiles  []FileItem // 实际加载并注入 system prompt 的常驻文件
	SkippedFiles []FileItem // 因超限等原因被整份跳过的常驻文件
	Topics       []FileItem // 按需专题列表（topics/*.md）
	TotalBytes   int64      // 已加载常驻文件的总字节数
	TotalTokens  int        // 已加载常驻文件的总折算 token 数
	PromptText   string     // 拼装好的 Markdown 提示词区段（无文件时为空）
}

// EstimateTokens 将字节数折算为 token 数。
func EstimateTokens(bytes int64) int {
	if bytes <= 0 {
		return 0
	}
	return int((bytes + BytesPerToken - 1) / BytesPerToken)
}

func scanAlwaysOn(workspaceRoot string) ([]FileItem, error) {
	if strings.TrimSpace(workspaceRoot) == "" {
		return nil, nil
	}
	var items []FileItem

	// 1. 仓库根目录 AGENTS.md（只读契约）
	agentsPath := filepath.Join(workspaceRoot, "AGENTS.md")
	if info, err := os.Stat(agentsPath); err == nil && !info.IsDir() {
		items = append(items, FileItem{
			Name:     "AGENTS.md",
			RelPath:  "AGENTS.md",
			Path:     agentsPath,
			Source:   "repo",
			Kind:     "repo",
			ReadOnly: true,
			Bytes:    info.Size(),
			Tokens:   EstimateTokens(info.Size()),
		})
	}

	// 2. 工作区 .ecdi/memory/ 直接层 *.md
	wsMemDir := filepath.Join(workspaceRoot, ".ecdi", "memory")
	entries, err := os.ReadDir(wsMemDir)
	if err != nil {
		if os.IsNotExist(err) {
			return items, nil
		}
		return nil, err
	}

	var indexItem *FileItem
	var legacyItems []FileItem
	for _, entry := range entries {
		if entry.IsDir() {
			continue
		}
		name := entry.Name()
		if !strings.EqualFold(filepath.Ext(name), ".md") {
			continue
		}
		info, err := entry.Info()
		if err != nil {
			continue
		}
		item := FileItem{
			Name:    name,
			RelPath: filepath.ToSlash(filepath.Join(".ecdi", "memory", name)),
			Path:    filepath.Join(wsMemDir, name),
			Source:  "workspace",
			Kind:    "legacy",
			Bytes:   info.Size(),
			Tokens:  EstimateTokens(info.Size()),
		}
		if strings.EqualFold(name, "MEMORY.md") {
			item.Kind = "index"
			cp := item
			indexItem = &cp
		} else {
			legacyItems = append(legacyItems, item)
		}
	}

	if indexItem != nil {
		items = append(items, *indexItem)
	}
	sort.Slice(legacyItems, func(i, j int) bool {
		return legacyItems[i].Name < legacyItems[j].Name
	})
	items = append(items, legacyItems...)
	return items, nil
}

// Load 加载纯工作区记忆：
// 1. 常驻层：AGENTS.md（只读）-> .ecdi/memory/MEMORY.md -> .ecdi/memory/*.md（排序）；
//    若 contextLimit > 0，常驻层累加折算 token ≤ contextLimit * 10%，超限整份跳过；
// 2. 按需专题层：.ecdi/memory/topics/*.md（仅解析元数据与 refs 过时状态，不整份注入 system prompt）。
func Load(workspaceRoot string, contextLimit int) (*MemoryResult, error) {
	res := &MemoryResult{}
	if strings.TrimSpace(workspaceRoot) == "" {
		return res, nil
	}

	candidates, err := scanAlwaysOn(workspaceRoot)
	if err != nil {
		return nil, fmt.Errorf("scan workspace memory: %w", err)
	}

	var tokenBudget int
	hasBudget := contextLimit > 0
	if hasBudget {
		tokenBudget = int(float64(contextLimit) * MemoryLimitRatio)
	}

	currTokens := 0
	for _, cand := range candidates {
		item := cand
		if hasBudget && (currTokens+item.Tokens > tokenBudget) {
			item.Skipped = true
			item.SkipReason = fmt.Sprintf("超出容量上限 10%%（需要 %d tokens，剩余预算 %d tokens）",
				item.Tokens, tokenBudget-currTokens)
			res.SkippedFiles = append(res.SkippedFiles, item)
			res.Files = append(res.Files, item)
			continue
		}

		data, err := os.ReadFile(item.Path)
		if err != nil {
			item.Skipped = true
			item.SkipReason = fmt.Sprintf("读取失败: %v", err)
			res.SkippedFiles = append(res.SkippedFiles, item)
			res.Files = append(res.Files, item)
			continue
		}

		item.Content = string(data)
		currTokens += item.Tokens
		res.TotalBytes += item.Bytes
		res.TotalTokens += item.Tokens
		res.LoadedFiles = append(res.LoadedFiles, item)
		res.Files = append(res.Files, item)
	}

	topics, err := scanTopics(workspaceRoot)
	if err != nil {
		return nil, fmt.Errorf("scan workspace topics: %w", err)
	}
	for _, t := range topics {
		res.Topics = append(res.Topics, t)
		res.Files = append(res.Files, t)
	}

	if len(res.LoadedFiles) > 0 || len(res.Topics) > 0 {
		res.PromptText = FormatSystemPrompt(res.LoadedFiles, res.Topics)
	}

	return res, nil
}

// FormatSystemPrompt 将成功加载的记忆文件与专题索引拼装为 System Prompt 的独立区段。
func FormatSystemPrompt(loaded []FileItem, topics []FileItem) string {
	if len(loaded) == 0 && len(topics) == 0 {
		return ""
	}

	var repoFiles []FileItem
	var wsFiles []FileItem
	hasManagedIndex := false
	for _, f := range loaded {
		if f.Source == "repo" || f.Kind == "repo" {
			repoFiles = append(repoFiles, f)
		} else {
			wsFiles = append(wsFiles, f)
			if f.Kind == "index" && strings.Contains(f.Content, IndexStartMarker) {
				hasManagedIndex = true
			}
		}
	}

	var sb strings.Builder
	if len(repoFiles) > 0 {
		sb.WriteString("\n\n## 项目契约 (AGENTS.md)\n\n")
		sb.WriteString("以下为当前仓库根目录的只读协作契约（团队共享，不可用记忆工具修改）：\n")
		for _, f := range repoFiles {
			sb.WriteString("\n")
			sb.WriteString(strings.TrimSpace(f.Content))
			sb.WriteString("\n")
		}
	}

	if len(wsFiles) > 0 || len(topics) > 0 {
		sb.WriteString("\n\n## 工作区记忆 (Workspace Memory)\n\n")
		sb.WriteString("以下为当前工作区私有长期记忆，作为指导上下文。请在回复时遵从其中的约定：\n")
		for _, f := range wsFiles {
			sb.WriteString(fmt.Sprintf("\n### [工作区] %s\n\n", f.Name))
			sb.WriteString(strings.TrimSpace(f.Content))
			sb.WriteString("\n")
		}
		if len(topics) > 0 && !hasManagedIndex {
			sb.WriteString("\n### 专题索引（按需使用 memory_read / memory_search 读取）\n\n")
			for _, t := range topics {
				slug := strings.TrimSuffix(strings.TrimPrefix(t.Name, "topics/"), ".md")
				line := fmt.Sprintf("- `%s`", slug)
				if t.Type != "" {
					line += fmt.Sprintf(" (%s)", t.Type)
				}
				if t.Summary != "" {
					line += ": " + t.Summary
				}
				if len(t.Paths) > 0 {
					line += " [paths: " + strings.Join(t.Paths, ", ") + "]"
				}
				if t.Stale {
					line += " [待复核]"
				}
				sb.WriteString(line + "\n")
			}
		}
	}

	return sb.String()
}

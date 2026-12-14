package memory

import (
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"time"
)

var slugRE = regexp.MustCompile(`^[a-z0-9][a-z0-9_-]{0,63}$`)

var ValidTopicTypes = map[string]bool{
	"preference":   true,
	"decision":     true,
	"pitfall":      true,
	"project_fact": true,
}

// TopicEntry 表示一条工作区专题记忆的完整解析结果。
type TopicEntry struct {
	Slug      string
	RelPath   string
	Path      string
	Type      string
	Summary   string
	Paths     []string
	Refs      []string
	Updated   string
	Body      string
	Raw       string
	Stale     bool
	StaleRefs []string
	Bytes     int64
	Tokens    int
}

// SaveTopicReq 保存专题记忆请求。
type SaveTopicReq struct {
	Slug    string
	Type    string
	Summary string
	Content string
	Paths   []string
	Refs    []string
}

// SaveTopicResult 保存专题记忆结果。
type SaveTopicResult struct {
	TopicRelPath string
	IndexRelPath string
	Created      bool
	Updated      string
}

// DeleteTopicResult 删除专题记忆结果。
type DeleteTopicResult struct {
	TopicRelPath string
	IndexRelPath string
}

// ValidateSlug 校验专题 slug（仅允许小写字母、数字、连字符、下划线，杜绝路径穿越）。
func ValidateSlug(slug string) error {
	s := strings.TrimSpace(slug)
	if !slugRE.MatchString(s) {
		return fmt.Errorf("无效 slug %q：仅允许 1–64 位小写字母、数字、-、_，且须以字母或数字开头", slug)
	}
	return nil
}

func topicsDir(workspaceRoot string) string {
	return filepath.Join(workspaceRoot, ".ecdi", "memory", "topics")
}

func indexFilePath(workspaceRoot string) string {
	return filepath.Join(workspaceRoot, ".ecdi", "memory", "MEMORY.md")
}

func normalizeLF(s string) string {
	return strings.ReplaceAll(strings.ReplaceAll(s, "\r\n", "\n"), "\r", "\n")
}

func parseInlineList(val string) []string {
	val = strings.TrimSpace(val)
	if strings.HasPrefix(val, "[") && strings.HasSuffix(val, "]") {
		val = strings.TrimSpace(val[1 : len(val)-1])
	}
	if val == "" {
		return nil
	}
	parts := strings.Split(val, ",")
	var out []string
	for _, p := range parts {
		item := strings.TrimSpace(p)
		item = strings.Trim(item, `"'`)
		if item != "" {
			out = append(out, item)
		}
	}
	return out
}

func parseFrontmatter(raw string) (meta map[string]string, lists map[string][]string, body string) {
	meta = map[string]string{}
	lists = map[string][]string{}
	text := normalizeLF(raw)
	if !strings.HasPrefix(text, "---\n") {
		return meta, lists, text
	}
	rest := text[4:]
	endIdx := strings.Index(rest, "\n---\n")
	endLen := 5
	if endIdx < 0 {
		if strings.HasSuffix(rest, "\n---") {
			endIdx = len(rest) - 4
			endLen = 4
		} else if strings.HasPrefix(rest, "---\n") {
			return meta, lists, rest[4:]
		} else {
			return meta, lists, text
		}
	}
	fmBlock := rest[:endIdx]
	body = strings.TrimPrefix(rest[endIdx+endLen:], "\n")

	var currentListKey string
	for _, line := range strings.Split(fmBlock, "\n") {
		trimmed := strings.TrimSpace(line)
		if trimmed == "" || strings.HasPrefix(trimmed, "#") {
			continue
		}
		if strings.HasPrefix(trimmed, "- ") && currentListKey != "" {
			item := strings.TrimSpace(strings.TrimPrefix(trimmed, "- "))
			item = strings.Trim(item, `"'`)
			if item != "" {
				lists[currentListKey] = append(lists[currentListKey], item)
			}
			continue
		}
		colon := strings.IndexByte(line, ':')
		if colon <= 0 {
			currentListKey = ""
			continue
		}
		key := strings.TrimSpace(line[:colon])
		val := strings.TrimSpace(line[colon+1:])
		if val == "" {
			currentListKey = key
			continue
		}
		currentListKey = ""
		if strings.HasPrefix(val, "[") && strings.HasSuffix(val, "]") {
			lists[key] = parseInlineList(val)
		} else {
			meta[key] = strings.Trim(val, `"'`)
		}
	}
	return meta, lists, body
}

func formatTopicMarkdown(req SaveTopicReq, updated string) string {
	var sb strings.Builder
	sb.WriteString("---\n")
	sb.WriteString("type: " + strings.TrimSpace(req.Type) + "\n")
	sb.WriteString("summary: " + quoteYAMLString(strings.TrimSpace(req.Summary)) + "\n")
	if len(req.Paths) > 0 {
		sb.WriteString("paths: " + formatYAMLInlineList(req.Paths) + "\n")
	}
	if len(req.Refs) > 0 {
		sb.WriteString("refs: " + formatYAMLInlineList(req.Refs) + "\n")
	}
	sb.WriteString("updated: " + updated + "\n")
	sb.WriteString("---\n\n")
	sb.WriteString(strings.TrimSpace(normalizeLF(req.Content)))
	sb.WriteString("\n")
	return sb.String()
}

func quoteYAMLString(s string) string {
	s = strings.ReplaceAll(s, "\n", " ")
	if strings.ContainsAny(s, `:#[]{}&*!|>'"%@`) {
		escaped := strings.ReplaceAll(s, `"`, `\"`)
		return `"` + escaped + `"`
	}
	return s
}

func formatYAMLInlineList(items []string) string {
	var quoted []string
	for _, it := range items {
		it = strings.TrimSpace(it)
		if it == "" {
			continue
		}
		escaped := strings.ReplaceAll(it, `"`, `\"`)
		quoted = append(quoted, `"`+escaped+`"`)
	}
	return "[" + strings.Join(quoted, ", ") + "]"
}

func checkRefsStale(workspaceRoot string, refs []string) (bool, []string) {
	if len(refs) == 0 || strings.TrimSpace(workspaceRoot) == "" {
		return false, nil
	}
	cleanRoot := filepath.Clean(workspaceRoot)
	var stale []string
	for _, ref := range refs {
		r := strings.TrimSpace(ref)
		if r == "" {
			continue
		}
		if filepath.IsAbs(r) {
			stale = append(stale, r)
			continue
		}
		abs := filepath.Clean(filepath.Join(cleanRoot, filepath.FromSlash(r)))
		rel, err := filepath.Rel(cleanRoot, abs)
		if err != nil || rel == ".." || strings.HasPrefix(filepath.ToSlash(rel), "../") {
			stale = append(stale, r)
			continue
		}
		if _, err := os.Stat(abs); err != nil {
			stale = append(stale, r)
		}
	}
	return len(stale) > 0, stale
}

func scanTopics(workspaceRoot string) ([]FileItem, error) {
	dir := topicsDir(workspaceRoot)
	entries, err := os.ReadDir(dir)
	if err != nil {
		if os.IsNotExist(err) {
			return nil, nil
		}
		return nil, err
	}
	var items []FileItem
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
		fullPath := filepath.Join(dir, name)
		raw, err := os.ReadFile(fullPath)
		if err != nil {
			continue
		}
		meta, lists, _ := parseFrontmatter(string(raw))
		stale, staleRefs := checkRefsStale(workspaceRoot, lists["refs"])
		items = append(items, FileItem{
			Name:      "topics/" + name,
			RelPath:   filepath.ToSlash(filepath.Join(".ecdi", "memory", "topics", name)),
			Path:      fullPath,
			Source:    "workspace",
			Kind:      "topic",
			Type:      meta["type"],
			Summary:   meta["summary"],
			Paths:     lists["paths"],
			Refs:      lists["refs"],
			Updated:   meta["updated"],
			Stale:     stale,
			StaleRefs: staleRefs,
			Bytes:     info.Size(),
			Tokens:    EstimateTokens(info.Size()),
		})
	}
	sort.Slice(items, func(i, j int) bool {
		return items[i].Name < items[j].Name
	})
	return items, nil
}

// ReadTopic 读取指定 slug 的专题记忆并检查 refs 过时状态。
func ReadTopic(workspaceRoot, slug string) (TopicEntry, error) {
	var out TopicEntry
	if err := ValidateSlug(slug); err != nil {
		return out, err
	}
	slug = strings.TrimSpace(slug)
	fullPath := filepath.Join(topicsDir(workspaceRoot), slug+".md")
	data, err := os.ReadFile(fullPath)
	if err != nil {
		return out, err
	}
	raw := string(data)
	meta, lists, body := parseFrontmatter(raw)
	stale, staleRefs := checkRefsStale(workspaceRoot, lists["refs"])
	return TopicEntry{
		Slug:      slug,
		RelPath:   filepath.ToSlash(filepath.Join(".ecdi", "memory", "topics", slug+".md")),
		Path:      fullPath,
		Type:      meta["type"],
		Summary:   meta["summary"],
		Paths:     lists["paths"],
		Refs:      lists["refs"],
		Updated:   meta["updated"],
		Body:      strings.TrimSpace(body),
		Raw:       raw,
		Stale:     stale,
		StaleRefs: staleRefs,
		Bytes:     int64(len(data)),
		Tokens:    EstimateTokens(int64(len(data))),
	}, nil
}

func matchPathFilter(filter string, paths []string) bool {
	if filter == "" {
		return true
	}
	f := filepath.ToSlash(strings.TrimSpace(filter))
	for _, p := range paths {
		ps := filepath.ToSlash(strings.TrimSpace(p))
		if ps == "" {
			continue
		}
		if ok, _ := filepath.Match(ps, f); ok {
			return true
		}
		if ok, _ := filepath.Match(f, ps); ok {
			return true
		}
		if strings.Contains(strings.ToLower(ps), strings.ToLower(f)) ||
			strings.Contains(strings.ToLower(f), strings.ToLower(strings.TrimSuffix(ps, "*"))) {
			return true
		}
	}
	return false
}

// SearchTopics 在工作区 topics/*.md 中按关键词、类型与关联路径检索记忆。
func SearchTopics(workspaceRoot, query, topicType, pathFilter string) ([]TopicEntry, error) {
	items, err := scanTopics(workspaceRoot)
	if err != nil {
		return nil, err
	}
	wantType := strings.TrimSpace(topicType)
	terms := strings.Fields(strings.ToLower(strings.TrimSpace(query)))

	type scored struct {
		entry TopicEntry
		score int
	}
	var hits []scored
	for _, item := range items {
		slug := strings.TrimSuffix(strings.TrimPrefix(item.Name, "topics/"), ".md")
		entry, err := ReadTopic(workspaceRoot, slug)
		if err != nil {
			continue
		}
		if wantType != "" && entry.Type != wantType {
			continue
		}
		if !matchPathFilter(pathFilter, entry.Paths) {
			continue
		}
		if len(terms) == 0 {
			hits = append(hits, scored{entry: entry, score: 1})
			continue
		}
		haySlug := strings.ToLower(entry.Slug)
		haySummary := strings.ToLower(entry.Summary)
		hayPaths := strings.ToLower(strings.Join(entry.Paths, " "))
		hayBody := strings.ToLower(entry.Body)
		score := 0
		matchedAll := true
		for _, term := range terms {
			termScore := 0
			if strings.Contains(haySlug, term) {
				termScore += 4
			}
			if strings.Contains(haySummary, term) {
				termScore += 3
			}
			if strings.Contains(hayPaths, term) {
				termScore += 2
			}
			if strings.Contains(hayBody, term) {
				termScore += 1
			}
			if termScore == 0 {
				matchedAll = false
				break
			}
			score += termScore
		}
		if matchedAll {
			hits = append(hits, scored{entry: entry, score: score})
		}
	}

	sort.Slice(hits, func(i, j int) bool {
		if hits[i].score != hits[j].score {
			return hits[i].score > hits[j].score
		}
		return hits[i].entry.Slug < hits[j].entry.Slug
	})

	out := make([]TopicEntry, 0, len(hits))
	for _, h := range hits {
		out = append(out, h.entry)
	}
	return out, nil
}

func renderManagedIndexBlock(topics []FileItem) string {
	var sb strings.Builder
	sb.WriteString(IndexStartMarker + "\n")
	sb.WriteString("### 专题索引（按需使用 memory_read / memory_search 读取）\n\n")
	if len(topics) == 0 {
		sb.WriteString("（暂无专题记忆）\n")
	} else {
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
	sb.WriteString(IndexEndMarker)
	return sb.String()
}

func buildUpdatedIndexContent(existing string, topics []FileItem) string {
	block := renderManagedIndexBlock(topics)
	norm := normalizeLF(existing)
	startIdx := strings.Index(norm, IndexStartMarker)
	endIdx := strings.Index(norm, IndexEndMarker)
	if startIdx >= 0 && endIdx > startIdx {
		before := strings.TrimRight(norm[:startIdx], "\n")
		after := strings.TrimLeft(norm[endIdx+len(IndexEndMarker):], "\n")
		var sb strings.Builder
		if before != "" {
			sb.WriteString(before)
			sb.WriteString("\n\n")
		}
		sb.WriteString(block)
		if after != "" {
			sb.WriteString("\n\n")
			sb.WriteString(after)
		}
		if !strings.HasSuffix(sb.String(), "\n") {
			sb.WriteString("\n")
		}
		return sb.String()
	}

	trimmed := strings.TrimRight(norm, "\n")
	if trimmed == "" {
		return "# 工作区记忆\n\n" + block + "\n"
	}
	return trimmed + "\n\n" + block + "\n"
}

func validateSaveReq(req SaveTopicReq) error {
	if err := ValidateSlug(req.Slug); err != nil {
		return err
	}
	t := strings.TrimSpace(req.Type)
	if !ValidTopicTypes[t] {
		return fmt.Errorf("无效 type %q：必须是 preference / decision / pitfall / project_fact", req.Type)
	}
	if strings.TrimSpace(req.Summary) == "" {
		return fmt.Errorf("summary 不能为空")
	}
	if strings.TrimSpace(req.Content) == "" {
		return fmt.Errorf("content 不能为空")
	}
	return nil
}

// PreviewSaveTopic 只读预演保存专题后的文件内容与索引内容（供 ask diff 展示）。
func PreviewSaveTopic(workspaceRoot string, req SaveTopicReq) (topicRel, topicNew, indexRel, indexNew string, err error) {
	if err := validateSaveReq(req); err != nil {
		return "", "", "", "", err
	}
	slug := strings.TrimSpace(req.Slug)
	updated := time.Now().Format("2006-01-02")
	topicRel = filepath.ToSlash(filepath.Join(".ecdi", "memory", "topics", slug+".md"))
	topicNew = formatTopicMarkdown(req, updated)

	topics, err := scanTopics(workspaceRoot)
	if err != nil {
		return "", "", "", "", err
	}
	newItem := FileItem{
		Name:    "topics/" + slug + ".md",
		Type:    strings.TrimSpace(req.Type),
		Summary: strings.TrimSpace(req.Summary),
		Paths:   req.Paths,
		Refs:    req.Refs,
	}
	replaced := false
	for i := range topics {
		if topics[i].Name == newItem.Name {
			topics[i] = newItem
			replaced = true
			break
		}
	}
	if !replaced {
		topics = append(topics, newItem)
		sort.Slice(topics, func(i, j int) bool { return topics[i].Name < topics[j].Name })
	}

	idxPath := indexFilePath(workspaceRoot)
	existingIdx, _ := os.ReadFile(idxPath)
	indexRel = filepath.ToSlash(filepath.Join(".ecdi", "memory", "MEMORY.md"))
	indexNew = buildUpdatedIndexContent(string(existingIdx), topics)
	return topicRel, topicNew, indexRel, indexNew, nil
}

// SaveTopic 写入或更新工作区专题记忆，并原子同步 MEMORY.md 受控索引区。
func SaveTopic(workspaceRoot string, req SaveTopicReq) (SaveTopicResult, error) {
	var res SaveTopicResult
	if err := validateSaveReq(req); err != nil {
		return res, err
	}
	slug := strings.TrimSpace(req.Slug)
	dir := topicsDir(workspaceRoot)
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return res, fmt.Errorf("创建专题目录失败: %w", err)
	}
	topicPath := filepath.Join(dir, slug+".md")
	_, statErr := os.Stat(topicPath)
	created := os.IsNotExist(statErr)

	updated := time.Now().Format("2006-01-02")
	topicBody := formatTopicMarkdown(req, updated)
	if err := os.WriteFile(topicPath, []byte(topicBody), 0o644); err != nil {
		return res, fmt.Errorf("写入专题文件失败: %w", err)
	}

	topics, err := scanTopics(workspaceRoot)
	if err != nil {
		return res, err
	}
	idxPath := indexFilePath(workspaceRoot)
	existingIdx, _ := os.ReadFile(idxPath)
	newIdx := buildUpdatedIndexContent(string(existingIdx), topics)
	if err := os.WriteFile(idxPath, []byte(newIdx), 0o644); err != nil {
		return res, fmt.Errorf("更新 MEMORY.md 索引失败: %w", err)
	}

	res.TopicRelPath = filepath.ToSlash(filepath.Join(".ecdi", "memory", "topics", slug+".md"))
	res.IndexRelPath = filepath.ToSlash(filepath.Join(".ecdi", "memory", "MEMORY.md"))
	res.Created = created
	res.Updated = updated
	return res, nil
}

// PreviewDeleteTopic 只读预演删除专题（供 ask diff 展示）。
func PreviewDeleteTopic(workspaceRoot, slug string) (topicRel, oldContent string, err error) {
	if err := ValidateSlug(slug); err != nil {
		return "", "", err
	}
	slug = strings.TrimSpace(slug)
	topicPath := filepath.Join(topicsDir(workspaceRoot), slug+".md")
	data, err := os.ReadFile(topicPath)
	if err != nil {
		return "", "", err
	}
	topicRel = filepath.ToSlash(filepath.Join(".ecdi", "memory", "topics", slug+".md"))
	return topicRel, string(data), nil
}

// DeleteTopic 删除指定专题记忆，并同步更新 MEMORY.md 受控索引区。
func DeleteTopic(workspaceRoot, slug string) (DeleteTopicResult, error) {
	var res DeleteTopicResult
	if err := ValidateSlug(slug); err != nil {
		return res, err
	}
	slug = strings.TrimSpace(slug)
	topicPath := filepath.Join(topicsDir(workspaceRoot), slug+".md")
	if _, err := os.Stat(topicPath); err != nil {
		return res, err
	}
	if err := os.Remove(topicPath); err != nil {
		return res, fmt.Errorf("删除专题文件失败: %w", err)
	}

	topics, err := scanTopics(workspaceRoot)
	if err != nil {
		return res, err
	}
	idxPath := indexFilePath(workspaceRoot)
	if existingIdx, err := os.ReadFile(idxPath); err == nil {
		newIdx := buildUpdatedIndexContent(string(existingIdx), topics)
		if err := os.WriteFile(idxPath, []byte(newIdx), 0o644); err != nil {
			return res, fmt.Errorf("更新 MEMORY.md 索引失败: %w", err)
		}
	}

	res.TopicRelPath = filepath.ToSlash(filepath.Join(".ecdi", "memory", "topics", slug+".md"))
	res.IndexRelPath = filepath.ToSlash(filepath.Join(".ecdi", "memory", "MEMORY.md"))
	return res, nil
}

package memory

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func TestLoad_NonExistentWorkspace(t *testing.T) {
	res, err := Load(filepath.Join(t.TempDir(), "missing"), 10000)
	if err != nil {
		t.Fatalf("unexpected error on missing workspace: %v", err)
	}
	if len(res.Files) != 0 || len(res.LoadedFiles) != 0 || len(res.Topics) != 0 {
		t.Fatalf("expected 0 files, got files=%d loaded=%d topics=%d",
			len(res.Files), len(res.LoadedFiles), len(res.Topics))
	}
	if res.PromptText != "" {
		t.Fatalf("expected empty prompt text, got %q", res.PromptText)
	}
}

func TestLoad_RepoAgentsAndWorkspaceHierarchy(t *testing.T) {
	ws := t.TempDir()
	if err := os.WriteFile(filepath.Join(ws, "AGENTS.md"), []byte("Repo Contract Rules"), 0o644); err != nil {
		t.Fatal(err)
	}
	memDir := filepath.Join(ws, ".ecdi", "memory")
	if err := os.MkdirAll(memDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(memDir, "MEMORY.md"), []byte("# Workspace Index\nUser custom rule"), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(memDir, "notes.md"), []byte("Legacy note"), 0o644); err != nil {
		t.Fatal(err)
	}

	res, err := Load(ws, 0)
	if err != nil {
		t.Fatalf("Load failed: %v", err)
	}
	if len(res.LoadedFiles) != 3 {
		t.Fatalf("expected 3 loaded files, got %d", len(res.LoadedFiles))
	}
	if res.LoadedFiles[0].Name != "AGENTS.md" || res.LoadedFiles[0].Source != "repo" || !res.LoadedFiles[0].ReadOnly {
		t.Fatalf("unexpected AGENTS.md item: %+v", res.LoadedFiles[0])
	}
	if res.LoadedFiles[1].Name != "MEMORY.md" || res.LoadedFiles[1].Kind != "index" || res.LoadedFiles[1].ReadOnly {
		t.Fatalf("unexpected MEMORY.md item: %+v", res.LoadedFiles[1])
	}
	if res.LoadedFiles[2].Name != "notes.md" || res.LoadedFiles[2].Kind != "legacy" {
		t.Fatalf("unexpected legacy item: %+v", res.LoadedFiles[2])
	}

	if !strings.Contains(res.PromptText, "## 项目契约 (AGENTS.md)") || !strings.Contains(res.PromptText, "Repo Contract Rules") {
		t.Errorf("PromptText missing AGENTS.md section: %s", res.PromptText)
	}
	if !strings.Contains(res.PromptText, "## 工作区记忆 (Workspace Memory)") || !strings.Contains(res.PromptText, "User custom rule") {
		t.Errorf("PromptText missing Workspace Memory section: %s", res.PromptText)
	}
}

func TestLoad_CapacityLimitAndTopicsExempt(t *testing.T) {
	ws := t.TempDir()
	wsDir := filepath.Join(ws, ".ecdi", "memory")
	topicsDir := filepath.Join(wsDir, "topics")
	if err := os.MkdirAll(topicsDir, 0o755); err != nil {
		t.Fatal(err)
	}

	// contextLimit = 1000 => 10% = 100 tokens = 400 bytes
	smallData := strings.Repeat("A", 100)
	if err := os.WriteFile(filepath.Join(wsDir, "1_small.md"), []byte(smallData), 0o644); err != nil {
		t.Fatal(err)
	}
	hugeData := strings.Repeat("B", 350)
	if err := os.WriteFile(filepath.Join(wsDir, "2_huge.md"), []byte(hugeData), 0o644); err != nil {
		t.Fatal(err)
	}
	tinyData := strings.Repeat("C", 40)
	if err := os.WriteFile(filepath.Join(wsDir, "3_tiny.md"), []byte(tinyData), 0o644); err != nil {
		t.Fatal(err)
	}
	// Topic body is large, but should NOT be skipped or injected whole into PromptText
	topicBody := "---\ntype: pitfall\nsummary: Big topic summary\n---\n\n" + strings.Repeat("Z", 2000)
	if err := os.WriteFile(filepath.Join(topicsDir, "big-topic.md"), []byte(topicBody), 0o644); err != nil {
		t.Fatal(err)
	}

	res, err := Load(ws, 1000)
	if err != nil {
		t.Fatalf("Load failed: %v", err)
	}
	if len(res.LoadedFiles) != 2 || len(res.SkippedFiles) != 1 || len(res.Topics) != 1 {
		t.Fatalf("unexpected counts: loaded=%d skipped=%d topics=%d",
			len(res.LoadedFiles), len(res.SkippedFiles), len(res.Topics))
	}
	if res.SkippedFiles[0].Name != "2_huge.md" {
		t.Errorf("expected 2_huge.md skipped, got %s", res.SkippedFiles[0].Name)
	}
	if strings.Contains(res.PromptText, hugeData) {
		t.Errorf("skipped file leaked into PromptText")
	}
	if strings.Contains(res.PromptText, strings.Repeat("Z", 100)) {
		t.Errorf("topic body leaked into PromptText")
	}
	if !strings.Contains(res.PromptText, "Big topic summary") {
		t.Errorf("topic summary missing from PromptText: %s", res.PromptText)
	}
}

func TestTopics_SaveSearchReadDeleteAndStale(t *testing.T) {
	ws := t.TempDir()
	memDir := filepath.Join(ws, ".ecdi", "memory")
	if err := os.MkdirAll(memDir, 0o755); err != nil {
		t.Fatal(err)
	}
	// Pre-existing user prose in MEMORY.md
	if err := os.WriteFile(filepath.Join(memDir, "MEMORY.md"), []byte("# 手写规则\n\n永远使用 LF。\n"), 0o644); err != nil {
		t.Fatal(err)
	}
	// Create a valid ref file
	if err := os.WriteFile(filepath.Join(ws, "present.txt"), []byte("ok"), 0o644); err != nil {
		t.Fatal(err)
	}

	// Reject invalid slug
	if err := ValidateSlug("../escape"); err == nil {
		t.Fatal("expected error for path traversal slug")
	}

	// Save topic
	saveRes, err := SaveTopic(ws, SaveTopicReq{
		Slug:    "msvc-clean",
		Type:    "pitfall",
		Summary: "修改头文件后需 clean-first",
		Content: "中文 MSVC /showIncludes 会导致增量编译错位。",
		Paths:   []string{"gui/src/*.h"},
		Refs:    []string{"present.txt", "missing.txt"},
	})
	if err != nil {
		t.Fatalf("SaveTopic failed: %v", err)
	}
	if !saveRes.Created {
		t.Errorf("expected Created=true")
	}

	// Verify user prose preserved in MEMORY.md
	idxBytes, err := os.ReadFile(filepath.Join(memDir, "MEMORY.md"))
	if err != nil {
		t.Fatal(err)
	}
	idxStr := string(idxBytes)
	if !strings.Contains(idxStr, "永远使用 LF。") || !strings.Contains(idxStr, IndexStartMarker) || !strings.Contains(idxStr, "`msvc-clean`") {
		t.Fatalf("MEMORY.md did not preserve prose or update index: %s", idxStr)
	}

	// ReadTopic & stale check
	entry, err := ReadTopic(ws, "msvc-clean")
	if err != nil {
		t.Fatalf("ReadTopic failed: %v", err)
	}
	if !entry.Stale || len(entry.StaleRefs) != 1 || entry.StaleRefs[0] != "missing.txt" {
		t.Fatalf("expected stale ref missing.txt, got stale=%v refs=%v", entry.Stale, entry.StaleRefs)
	}

	// SearchTopics
	hits, err := SearchTopics(ws, "MSVC", "pitfall", "gui/src/App.h")
	if err != nil {
		t.Fatalf("SearchTopics failed: %v", err)
	}
	if len(hits) != 1 || hits[0].Slug != "msvc-clean" {
		t.Fatalf("expected 1 hit msvc-clean, got %+v", hits)
	}

	// DeleteTopic
	if _, err := DeleteTopic(ws, "msvc-clean"); err != nil {
		t.Fatalf("DeleteTopic failed: %v", err)
	}
	idxBytes2, _ := os.ReadFile(filepath.Join(memDir, "MEMORY.md"))
	if strings.Contains(string(idxBytes2), "`msvc-clean`") {
		t.Fatalf("deleted topic still in MEMORY.md: %s", string(idxBytes2))
	}
}

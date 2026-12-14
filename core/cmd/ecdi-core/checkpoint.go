package main

import (
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"time"
)

const (
	checkpointMaxFileBytes = 2 << 20 // 单文件快照上限 2MB
	checkpointMaxTurns     = 50      // 单会话保留最近 N 轮检查点
)

var errCheckpointDrift = errors.New("checkpoint rollback drift detected")

type stagedSnapshot struct {
	relPath    string
	absPath    string
	existed    bool
	data       []byte
	mode       fs.FileMode
	binary     bool
	skipped    bool
	skipReason string
}

type checkpointSkippedFile struct {
	Path   string `json:"path"`
	Reason string `json:"reason"`
}

type checkpointManifestFile struct {
	Path     string `json:"path"`
	Existed  bool   `json:"existed"`
	Mode     uint32 `json:"mode"`
	Binary   bool   `json:"binary"`
	Backup   string `json:"backup,omitempty"`
	PostHash string `json:"postHash,omitempty"`
}

type checkpointFileDiff struct {
	Path    string `json:"path"`
	Status  string `json:"status"` // "modified" | "created"
	Added   int    `json:"added"`
	Removed int    `json:"removed"`
	Binary  bool   `json:"binary"`
	Diff    string `json:"diff"`
}

type turnCheckpoint struct {
	Turn      int                      `json:"turn"`
	Session   string                   `json:"session"`
	CreatedAt string                   `json:"createdAt"`
	Label     string                   `json:"label"`
	Reverted  bool                     `json:"reverted"`
	Files     []checkpointManifestFile `json:"files"`
	Diffs     []checkpointFileDiff     `json:"diffs"`
	Skipped   []checkpointSkippedFile  `json:"skipped,omitempty"`
}

type rollbackResult struct {
	RevertedTurns []int
	Restored      []string
	Deleted       []string
	Skipped       []checkpointSkippedFile
	Drifted       []string
}

type checkpointStore struct {
	root      string
	sessionID string
	dir       string

	currentTurn  int
	currentLabel string
	staged       map[string]*stagedSnapshot
	stagedOrder  []string
	skipped      map[string]checkpointSkippedFile
	skippedOrder []string
	turns        []*turnCheckpoint
}

func sanitizeCheckpointID(id string) string {
	trimmed := strings.TrimSpace(id)
	if trimmed == "" {
		trimmed = "default"
	}
	var b strings.Builder
	for _, r := range trimmed {
		if (r >= 'a' && r <= 'z') || (r >= 'A' && r <= 'Z') ||
			(r >= '0' && r <= '9') || r == '-' || r == '_' {
			b.WriteRune(r)
		} else {
			b.WriteByte('_')
		}
		if b.Len() >= 48 {
			break
		}
	}
	prefix := b.String()
	if prefix == "" {
		prefix = "default"
	}
	sum := sha256.Sum256([]byte(id))
	return fmt.Sprintf("%s-%s", prefix, hex.EncodeToString(sum[:4]))
}

func newCheckpointStore(root, sessionID string) *checkpointStore {
	if strings.TrimSpace(root) == "" {
		return nil
	}
	return &checkpointStore{
		root:      root,
		sessionID: sessionID,
		dir:       filepath.Join(root, ".ecdi", "checkpoints", sanitizeCheckpointID(sessionID)),
		staged:    map[string]*stagedSnapshot{},
		skipped:   map[string]checkpointSkippedFile{},
	}
}

func isCheckpointInternalPath(rel string) bool {
	norm := strings.ToLower(filepath.ToSlash(strings.TrimSpace(rel)))
	return norm == ".ecdi/checkpoints" || strings.HasPrefix(norm, ".ecdi/checkpoints/") ||
		norm == ".ecdi/sessions" || strings.HasPrefix(norm, ".ecdi/sessions/")
}

func (cs *checkpointStore) loadFromDisk() {
	if cs == nil || cs.dir == "" {
		return
	}
	entries, err := os.ReadDir(cs.dir)
	if err != nil {
		return
	}
	var loaded []*turnCheckpoint
	for _, ent := range entries {
		if !ent.IsDir() || !strings.HasPrefix(ent.Name(), "t") {
			continue
		}
		if _, err := strconv.Atoi(strings.TrimPrefix(ent.Name(), "t")); err != nil {
			continue
		}
		mpath := filepath.Join(cs.dir, ent.Name(), "manifest.json")
		raw, err := os.ReadFile(mpath)
		if err != nil {
			continue
		}
		var cp turnCheckpoint
		if json.Unmarshal(raw, &cp) != nil || cp.Turn < 1 || cp.Session != cs.sessionID {
			continue
		}
		loaded = append(loaded, &cp)
	}
	sort.Slice(loaded, func(i, j int) bool { return loaded[i].Turn < loaded[j].Turn })
	cs.turns = loaded
}

func (cs *checkpointStore) beginTurn(turn int, label string) {
	if cs == nil {
		return
	}
	cs.currentTurn = turn
	cs.currentLabel = label
	cs.staged = map[string]*stagedSnapshot{}
	cs.stagedOrder = nil
	cs.skipped = map[string]checkpointSkippedFile{}
	cs.skippedOrder = nil
}

func (cs *checkpointStore) preparePreWrite(rawPath string) *stagedSnapshot {
	if cs == nil || strings.TrimSpace(rawPath) == "" {
		return nil
	}
	abs, err := resolveInWorkspace(cs.root, rawPath)
	if err != nil {
		return nil
	}
	relRaw, err := filepath.Rel(filepath.Clean(cs.root), abs)
	if err != nil {
		return nil
	}
	rel := filepath.ToSlash(relRaw)
	if isCheckpointInternalPath(rel) {
		return nil
	}
	key := strings.ToLower(rel)
	if _, exists := cs.staged[key]; exists {
		return nil
	}
	if _, exists := cs.skipped[key]; exists {
		return nil
	}

	snap := &stagedSnapshot{
		relPath: rel,
		absPath: abs,
		mode:    0o644,
	}
	info, serr := os.Stat(abs)
	if serr != nil {
		if os.IsNotExist(serr) {
			snap.existed = false
			return snap
		}
		snap.skipped = true
		snap.skipReason = fmt.Sprintf("读取原文件元信息失败：%v", serr)
		return snap
	}
	if info.IsDir() {
		snap.skipped = true
		snap.skipReason = "目标是目录"
		return snap
	}
	if info.Size() > checkpointMaxFileBytes {
		snap.skipped = true
		snap.skipReason = fmt.Sprintf("原文件超过快照上限（%s > 2.00 MB）", formatHumanBytes(info.Size()))
		return snap
	}
	data, rerr := os.ReadFile(abs)
	if rerr != nil {
		snap.skipped = true
		snap.skipReason = fmt.Sprintf("读取原文件内容失败：%v", rerr)
		return snap
	}
	snap.existed = true
	snap.data = data
	snap.mode = info.Mode().Perm()
	if snap.mode == 0 {
		snap.mode = 0o644
	}
	snap.binary = hasNUL(data)
	return snap
}

func (cs *checkpointStore) recordPreWrite(snap *stagedSnapshot) {
	if cs == nil || snap == nil {
		return
	}
	key := strings.ToLower(snap.relPath)
	if _, exists := cs.staged[key]; exists {
		return
	}
	if _, exists := cs.skipped[key]; exists {
		return
	}
	if snap.skipped {
		if cs.skipped == nil {
			cs.skipped = map[string]checkpointSkippedFile{}
		}
		cs.skipped[key] = checkpointSkippedFile{
			Path:   snap.relPath,
			Reason: snap.skipReason,
		}
		cs.skippedOrder = append(cs.skippedOrder, key)
		return
	}
	cs.staged[key] = snap
	cs.stagedOrder = append(cs.stagedOrder, key)
}

func (cs *checkpointStore) commitTurn() (*turnCheckpoint, []checkpointSkippedFile, error) {
	if cs == nil {
		return nil, nil, nil
	}
	var skippedList []checkpointSkippedFile
	for _, k := range cs.skippedOrder {
		if sk, ok := cs.skipped[k]; ok {
			skippedList = append(skippedList, sk)
		}
	}
	cs.skipped = map[string]checkpointSkippedFile{}
	cs.skippedOrder = nil

	if len(cs.stagedOrder) == 0 {
		return nil, skippedList, nil
	}
	turnDir := filepath.Join(cs.dir, fmt.Sprintf("t%d", cs.currentTurn))
	filesDir := filepath.Join(turnDir, "files")
		if err := os.MkdirAll(filesDir, 0o755); err != nil {
		return nil, skippedList, err
	}

	cp := &turnCheckpoint{
		Turn:      cs.currentTurn,
		Session:   cs.sessionID,
		CreatedAt: time.Now().UTC().Format("2006-01-02T15:04:05.000Z"),
		Label:     cs.currentLabel,
		Files:     make([]checkpointManifestFile, 0, len(cs.stagedOrder)),
		Diffs:     make([]checkpointFileDiff, 0, len(cs.stagedOrder)),
		Skipped:   skippedList,
	}

	for idx, key := range cs.stagedOrder {
		snap := cs.staged[key]
		if snap == nil {
			continue
		}
		mf := checkpointManifestFile{
			Path:    snap.relPath,
			Existed: snap.existed,
			Mode:    uint32(snap.mode),
			Binary:  snap.binary,
		}
		if snap.existed {
			bakName := fmt.Sprintf("%d.bak", idx)
			if err := os.WriteFile(filepath.Join(filesDir, bakName), snap.data, 0o644); err != nil {
				return nil, skippedList, err
			}
			mf.Backup = filepath.ToSlash(filepath.Join("files", bakName))
		}

		fd := checkpointFileDiff{
			Path:   snap.relPath,
			Status: "modified",
			Binary: snap.binary,
		}
		if !snap.existed {
			fd.Status = "created"
		}
		curData, rerr := os.ReadFile(snap.absPath)
		if rerr != nil {
			if os.IsNotExist(rerr) && snap.existed {
				fd.Status = "deleted"
				if snap.binary {
					fd.Binary = true
					fd.Diff = "（已删除二进制文件）"
				} else {
					body, _, removed := unifiedDiffWithStats(string(snap.data), "")
					fd.Removed = removed
					if body != "" {
						fd.Diff = fmt.Sprintf("--- a/%s\n+++ /dev/null\n%s", snap.relPath, body)
					} else {
						fd.Diff = "（已删除空文件）"
					}
				}
			} else {
				fd.Diff = fmt.Sprintf("（无法读取变更后文件：%v）", rerr)
			}
		} else {
			sum := sha256.Sum256(curData)
			mf.PostHash = hex.EncodeToString(sum[:])
			if snap.binary || hasNUL(curData) {
				fd.Binary = true
				fd.Diff = "（二进制文件变更）"
			} else {
				oldText := ""
				if snap.existed {
					oldText = string(snap.data)
				}
				body, added, removed := unifiedDiffWithStats(oldText, string(curData))
				fd.Added = added
				fd.Removed = removed
				if body == "" {
					fd.Diff = "（内容无变化）"
				} else if !snap.existed {
					fd.Diff = fmt.Sprintf("--- /dev/null\n+++ b/%s\n%s", snap.relPath, body)
				} else {
					fd.Diff = fmt.Sprintf("--- a/%s\n+++ b/%s\n%s", snap.relPath, snap.relPath, body)
				}
			}
		}
		cp.Files = append(cp.Files, mf)
		cp.Diffs = append(cp.Diffs, fd)
	}

	if err := writeCheckpointManifest(turnDir, cp); err != nil {
		return nil, skippedList, err
	}
	cs.turns = append(cs.turns, cp)
	cs.staged = map[string]*stagedSnapshot{}
	cs.stagedOrder = nil

	if len(cs.turns) > checkpointMaxTurns {
		excess := len(cs.turns) - checkpointMaxTurns
		for i := 0; i < excess; i++ {
			oldTurn := cs.turns[i].Turn
			_ = os.RemoveAll(filepath.Join(cs.dir, fmt.Sprintf("t%d", oldTurn)))
		}
		cs.turns = cs.turns[excess:]
	}
	return cp, skippedList, nil
}

func writeCheckpointManifest(turnDir string, cp *turnCheckpoint) error {
	raw, err := json.MarshalIndent(cp, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(filepath.Join(turnDir, "manifest.json"), raw, 0o644)
}

func (cs *checkpointStore) rollbackToTurn(targetTurn int, force bool) (rollbackResult, error) {
	var res rollbackResult
	if cs == nil {
		return res, fmt.Errorf("检查点存储未初始化")
	}
	var targets []*turnCheckpoint
	for _, cp := range cs.turns {
		if !cp.Reverted && cp.Turn >= targetTurn {
			targets = append(targets, cp)
		}
	}
	if len(targets) == 0 {
		return res, fmt.Errorf("未找到第 %d 轮及之后的可撤销检查点", targetTurn)
	}
	sort.Slice(targets, func(i, j int) bool { return targets[i].Turn > targets[j].Turn })

	if !force {
		checked := map[string]bool{}
		var drifted []string
		for _, cp := range targets {
			for _, mf := range cp.Files {
				key := strings.ToLower(mf.Path)
				if checked[key] {
					continue
				}
				checked[key] = true
				if mf.PostHash == "" {
					continue
				}
				abs, err := resolveInWorkspace(cs.root, mf.Path)
				if err != nil {
					drifted = append(drifted, mf.Path)
					continue
				}
				cur, rerr := os.ReadFile(abs)
				if rerr != nil {
					if os.IsNotExist(rerr) {
						if mf.Existed {
							drifted = append(drifted, mf.Path)
						}
					} else {
						drifted = append(drifted, mf.Path)
					}
					continue
				}
				sum := sha256.Sum256(cur)
				if hex.EncodeToString(sum[:]) != mf.PostHash {
					drifted = append(drifted, mf.Path)
				}
			}
		}
		if len(drifted) > 0 {
			sort.Strings(drifted)
			res.Drifted = drifted
			return res, errCheckpointDrift
		}
	}

	restoredSet := map[string]bool{}
	deletedSet := map[string]bool{}
	skippedSet := map[string]bool{}

	for _, cp := range targets {
		for _, sk := range cp.Skipped {
			key := strings.ToLower(sk.Path)
			if !skippedSet[key] {
				skippedSet[key] = true
				res.Skipped = append(res.Skipped, sk)
			}
		}
		turnDir := filepath.Join(cs.dir, fmt.Sprintf("t%d", cp.Turn))
		for _, mf := range cp.Files {
			abs, err := resolveInWorkspace(cs.root, mf.Path)
			if err != nil {
				return res, err
			}
			if mf.Existed {
				bakPath := filepath.Join(turnDir, filepath.FromSlash(mf.Backup))
				data, err := os.ReadFile(bakPath)
				if err != nil {
					return res, fmt.Errorf("读取第 %d 轮备份 %s 失败：%v", cp.Turn, mf.Path, err)
				}
				if err := os.MkdirAll(filepath.Dir(abs), 0o755); err != nil {
					return res, fmt.Errorf("创建目录失败（%s）：%v", mf.Path, err)
				}
				perm := fs.FileMode(mf.Mode)
				if perm == 0 {
					perm = 0o644
				}
				if err := os.WriteFile(abs, data, perm); err != nil {
					return res, fmt.Errorf("恢复文件 %s 失败：%v", mf.Path, err)
				}
				if !restoredSet[mf.Path] {
					restoredSet[mf.Path] = true
					res.Restored = append(res.Restored, mf.Path)
				}
			} else {
				if err := os.Remove(abs); err != nil && !os.IsNotExist(err) {
					return res, fmt.Errorf("删除新建文件 %s 失败：%v", mf.Path, err)
				}
				if !deletedSet[mf.Path] {
					deletedSet[mf.Path] = true
					res.Deleted = append(res.Deleted, mf.Path)
				}
			}
		}
		cp.Reverted = true
		_ = writeCheckpointManifest(turnDir, cp)
		res.RevertedTurns = append(res.RevertedTurns, cp.Turn)
	}
	sort.Strings(res.Restored)
	sort.Strings(res.Deleted)
	return res, nil
}

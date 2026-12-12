package main

import (
	"bytes"
	"encoding/base64"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"hash/crc32"
	"image"
	"image/color"
	"image/gif"
	"image/jpeg"
	"image/png"
	"io"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"sync/atomic"
	"testing"

	"ecdi-fake-core/internal/wire"
)

func makeTestPNG(t *testing.T, w, h int, alpha uint8) []byte {
	t.Helper()
	img := image.NewNRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			img.SetNRGBA(x, y, color.NRGBA{R: 40, G: 120, B: 220, A: alpha})
		}
	}
	var buf bytes.Buffer
	if err := png.Encode(&buf, img); err != nil {
		t.Fatalf("png.Encode: %v", err)
	}
	return buf.Bytes()
}

func makeTestJPEG(t *testing.T, w, h int) []byte {
	t.Helper()
	img := image.NewRGBA(image.Rect(0, 0, w, h))
	for y := 0; y < h; y++ {
		for x := 0; x < w; x++ {
			img.SetRGBA(x, y, color.RGBA{R: 200, G: 80, B: 60, A: 255})
		}
	}
	var buf bytes.Buffer
	if err := jpeg.Encode(&buf, img, &jpeg.Options{Quality: 90}); err != nil {
		t.Fatalf("jpeg.Encode: %v", err)
	}
	return buf.Bytes()
}

func makeTestGIF(t *testing.T, w, h int) []byte {
	t.Helper()
	pal := color.Palette{color.Black, color.White}
	img := image.NewPaletted(image.Rect(0, 0, w, h), pal)
	var buf bytes.Buffer
	if err := gif.Encode(&buf, img, nil); err != nil {
		t.Fatalf("gif.Encode: %v", err)
	}
	return buf.Bytes()
}

func makeTestWebPVP8L(w, h int) []byte {
	b := make([]byte, 25)
	copy(b[0:4], "RIFF")
	binary.LittleEndian.PutUint32(b[4:8], uint32(len(b)-8))
	copy(b[8:12], "WEBP")
	copy(b[12:16], "VP8L")
	binary.LittleEndian.PutUint32(b[16:20], 5)
	b[20] = 0x2f
	bits := uint32(w-1) | (uint32(h-1) << 14)
	binary.LittleEndian.PutUint32(b[21:25], bits)
	return b
}

func TestReadImage_FormatsAndResize(t *testing.T) {
	root := setupWS(t)
	if err := os.WriteFile(filepath.Join(root, "small.png"), makeTestPNG(t, 64, 48, 255), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "photo.jpg"), makeTestJPEG(t, 80, 60), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "anim.gif"), makeTestGIF(t, 32, 32), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "shot.webp"), makeTestWebPVP8L(320, 240), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "big.png"), makeTestPNG(t, 2400, 1200, 255), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "alpha.png"), makeTestPNG(t, 2000, 1000, 128), 0o644); err != nil {
		t.Fatal(err)
	}

	// Small PNG preserved without resize
	res := executeTool("read_image", map[string]any{"path": "small.png", "detail": "low"}, root)
	if !res.OK || len(res.Images) != 1 {
		t.Fatalf("small.png failed: ok=%v out=%s", res.OK, res.Output)
	}
	if res.Images[0].MIMEType != "image/png" || res.Images[0].Resized || res.Images[0].Width != 64 || res.Images[0].Height != 48 || res.Images[0].Detail != "low" {
		t.Fatalf("unexpected small.png meta: %+v", res.Images[0])
	}
	if _, err := base64.StdEncoding.DecodeString(res.Images[0].Base64Data); err != nil {
		t.Fatalf("invalid base64: %v", err)
	}

	// JPEG / GIF / WebP
	if r := executeTool("read_image", map[string]any{"path": "photo.jpg"}, root); !r.OK || r.Images[0].MIMEType != "image/jpeg" {
		t.Fatalf("photo.jpg failed: %+v", r)
	}
	if r := executeTool("read_image", map[string]any{"path": "anim.gif"}, root); !r.OK || r.Images[0].MIMEType != "image/gif" {
		t.Fatalf("anim.gif failed: %+v", r)
	}
	if r := executeTool("read_image", map[string]any{"path": "shot.webp"}, root); !r.OK || r.Images[0].MIMEType != "image/webp" || r.Images[0].Width != 320 || r.Images[0].Height != 240 {
		t.Fatalf("shot.webp failed: %+v", r)
	}

	// Large PNG auto-downscales to default 1568x784
	bigRes := executeTool("read_image", map[string]any{"path": "big.png"}, root)
	if !bigRes.OK || len(bigRes.Images) != 1 {
		t.Fatalf("big.png failed: %s", bigRes.Output)
	}
	if !bigRes.Images[0].Resized || bigRes.Images[0].Width != 1568 || bigRes.Images[0].Height != 784 {
		t.Fatalf("big.png resize mismatch: %+v", bigRes.Images[0])
	}

	// Transparent PNG preserves alpha as PNG when within size cap
	alphaRes := executeTool("read_image", map[string]any{"path": "alpha.png", "max_dimension": float64(512)}, root)
	if !alphaRes.OK || !alphaRes.Images[0].Resized || alphaRes.Images[0].MIMEType != "image/png" || alphaRes.Images[0].Width != 512 || alphaRes.Images[0].Height != 256 {
		t.Fatalf("alpha.png resize mismatch: ok=%v out=%s img=%+v", alphaRes.OK, alphaRes.Output, alphaRes.Images)
	}
}

func TestReadImage_ErrorsAndReadFileHint(t *testing.T) {
	root := setupWS(t)
	if err := os.WriteFile(filepath.Join(root, "pic.png"), makeTestPNG(t, 16, 16, 255), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "icon.svg"), []byte(`<svg xmlns="http://www.w3.org/2000/svg"></svg>`), 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "empty.png"), nil, 0o644); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(root, "notes.txt"), []byte("hello"), 0o644); err != nil {
		t.Fatal(err)
	}

	// read_file on PNG hints read_image
	rf := executeTool("read_file", map[string]any{"path": "pic.png"}, root)
	if rf.OK || !strings.Contains(rf.Output, "read_image") {
		t.Fatalf("expected read_file to hint read_image on PNG, got ok=%v out=%q", rf.OK, rf.Output)
	}

	cases := []struct {
		name string
		args map[string]any
		want string
	}{
		{"missing path", map[string]any{}, "缺少 path"},
		{"directory", map[string]any{"path": "."}, "目录"},
		{"empty", map[string]any{"path": "empty.png"}, "为空"},
		{"escape", map[string]any{"path": "../secret.png"}, "越界"},
		{"svg", map[string]any{"path": "icon.svg"}, "read_file"},
		{"text", map[string]any{"path": "notes.txt"}, "不支持的图片格式"},
		{"bad detail", map[string]any{"path": "pic.png", "detail": "ultra"}, "detail"},
		{"bad max_dim", map[string]any{"path": "pic.png", "max_dimension": "big"}, "整数"},
	}
	for _, tc := range cases {
		r := executeTool("read_image", tc.args, root)
		if r.OK || !strings.Contains(r.Output, tc.want) {
			t.Errorf("%s: got ok=%v out=%q, want substring %q", tc.name, r.OK, r.Output, tc.want)
		}
	}

	// Decompression bomb header (10000 x 10000 = 100MP > 40MP) rejected before Decode
	bomb := make([]byte, 33)
	copy(bomb[0:8], []byte{0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a})
	binary.BigEndian.PutUint32(bomb[8:12], 13)
	copy(bomb[12:16], "IHDR")
	binary.BigEndian.PutUint32(bomb[16:20], 10000)
	binary.BigEndian.PutUint32(bomb[20:24], 10000)
	bomb[24] = 8
	bomb[25] = 6
	binary.BigEndian.PutUint32(bomb[29:33], crc32.ChecksumIEEE(bomb[12:29]))
	if err := os.WriteFile(filepath.Join(root, "bomb.png"), bomb, 0o644); err != nil {
		t.Fatal(err)
	}
	rBomb := executeTool("read_image", map[string]any{"path": "bomb.png"}, root)
	if rBomb.OK || !strings.Contains(rBomb.Output, "像素过高") {
		t.Fatalf("expected bomb rejection, got ok=%v out=%q", rBomb.OK, rBomb.Output)
	}
}

func TestReadImage_MaskingAndBudget(t *testing.T) {
	img := chatImage{
		MIMEType:   "image/png",
		Base64Data: strings.Repeat("AAAA", 1024),
		Path:       "a.png",
		Width:      1024,
		Height:     768,
		RawBytes:   3072,
	}
	hist := []chatMessage{
		{Role: "assistant", ToolCalls: []apiToolCall{{ID: "c1", Type: "function", Function: funcSpec{Name: "read_image"}}}},
		{Role: "tool", ToolCallID: "c1", Content: "[已读取图片] path=a.png", Images: []chatImage{img}},
		{Role: "assistant", ToolCalls: []apiToolCall{{ID: "c2", Type: "function", Function: funcSpec{Name: "read_file"}}}},
		{Role: "tool", ToolCallID: "c2", Content: "ok"},
	}

	if est := estimateChatMessage(hist[1]); est <= 256 {
		t.Fatalf("estimateChatMessage should include image tokens, got %d", est)
	}
	if b := historyToolPayloadBytes(hist); b < len(img.Base64Data) {
		t.Fatalf("historyToolPayloadBytes should include image base64 bytes, got %d", b)
	}

	masked, stats := maskHistory(hist, 1)
	if stats.ToolResults != 1 || len(masked[1].Images) != 0 || !strings.Contains(masked[1].Content, "历史图片载荷已折叠") {
		t.Fatalf("expected older image to be masked, got stats=%+v msg=%+v", stats, masked[1])
	}
}

func TestReadImage_SessionE2E(t *testing.T) {
	ws := setupWS(t)
	if err := os.WriteFile(filepath.Join(ws, "ui.png"), makeTestPNG(t, 32, 24, 255), 0o644); err != nil {
		t.Fatal(err)
	}

	var round atomic.Int32
	var secondReqMsgs []any

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		raw, _ := io.ReadAll(r.Body)
		var body map[string]any
		_ = json.Unmarshal(raw, &body)

		w.Header().Set("Content-Type", "text/event-stream")
		if round.Add(1) == 1 {
			fmt.Fprintf(w, "data: %s\n\n", deltaChunk("", "", `[{"index":0,"id":"call_img_1","function":{"name":"read_image","arguments":"{\"path\":\"ui.png\"}"}}]`))
			fmt.Fprint(w, "data: [DONE]\n\n")
			return
		}
		secondReqMsgs, _ = body["messages"].([]any)
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("图片已看清", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srv.Close)

	s, _, _, _ := newTestSession(t, srv.URL, "read_file,read_image,list_dir,find_files,grep", ws)
	defer func() {
		if s.ctxWriter != nil {
			_ = s.ctxWriter.Close()
		}
	}()

	s.history = append(s.history, chatMessage{Role: "user", Content: "看看 ui.png"})
	s.chatLoop(t.Context(), make(chan wire.GuiMsg, 4))

	if len(secondReqMsgs) < 4 {
		t.Fatalf("expected multimodal messages on round 2, got %d", len(secondReqMsgs))
	}
	last := secondReqMsgs[len(secondReqMsgs)-1].(map[string]any)
	if last["role"] != "user" {
		t.Fatalf("expected synthetic user image message at end, got %v", last)
	}
	ctxPath := filepath.Join(ws, ".ecdi", "sessions", s.sessionID+".context.jsonl")
	if rawCtx, err := os.ReadFile(ctxPath); err == nil {
		if strings.Contains(string(rawCtx), "data:image/png;base64,") {
			t.Fatalf(".context.jsonl must not contain base64 image data")
		}
	}
}


func TestPromptWithImages_EndToEnd(t *testing.T) {
	ws := t.TempDir()
	impDir := filepath.Join(ws, ".ecdi", "imports")
	if err := os.MkdirAll(impDir, 0o755); err != nil {
		t.Fatal(err)
	}
	imgPath := filepath.Join(impDir, "shot.png")
	if err := os.WriteFile(imgPath, makeTestPNG(t, 40, 30, 255), 0o644); err != nil {
		t.Fatal(err)
	}

	var seenImages bool
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		body, _ := io.ReadAll(r.Body)
		if strings.Contains(string(body), "data:image/png;base64,") {
			seenImages = true
		}
		w.Header().Set("Content-Type", "text/event-stream")
		fmt.Fprintf(w, "data: %s\n\n", deltaChunk("收到截图", "", ""))
		fmt.Fprint(w, "data: [DONE]\n\n")
	}))
	t.Cleanup(srv.Close)

	s, out, _, _ := newTestSession(t, srv.URL, "read_file,read_image", ws)
	defer func() {
		if s.ctxWriter != nil {
			_ = s.ctxWriter.Close()
		}
	}()

	s.handlePromptWithImages("帮我看看", "p1", []string{".ecdi/imports/shot.png"})

	if !seenImages {
		t.Fatalf("expected LLM request to carry base64 image data")
	}
	outStr := strings.Join(out.lines, "\n")
	if !strings.Contains(outStr, `".ecdi/imports/shot.png"`) {
		t.Fatalf("expected block_start to echo images, got:\n%s", outStr)
	}
	ctxPath := filepath.Join(ws, ".ecdi", "sessions", s.sessionID+".context.jsonl")
	if rawCtx, err := os.ReadFile(ctxPath); err == nil {
		if strings.Contains(string(rawCtx), "data:image/png;base64,") {
			t.Fatalf(".context.jsonl must not contain base64 image data")
		}
		if !strings.Contains(string(rawCtx), "[附带图片: .ecdi/imports/shot.png]") {
			t.Fatalf(".context.jsonl should record image path note, got:\n%s", string(rawCtx))
		}
	}
}

func TestPromptWithImages_RejectsEscapeMissingAndLimit(t *testing.T) {
	ws := t.TempDir()
	impDir := filepath.Join(ws, ".ecdi", "imports")
	if err := os.MkdirAll(impDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(filepath.Join(impDir, "a.png"), makeTestPNG(t, 16, 16, 255), 0o644); err != nil {
		t.Fatal(err)
	}

	s, out, _, _ := newTestSession(t, "http://127.0.0.1:1", "read_file", ws)

	s.handlePromptWithImages("escape", "p1", []string{"../outside.png"})
	s.handlePromptWithImages("missing", "p2", []string{".ecdi/imports/nope.png"})
	s.handlePromptWithImages("too many", "p3", []string{
		".ecdi/imports/a.png", ".ecdi/imports/a.png",
		".ecdi/imports/a.png", ".ecdi/imports/a.png", ".ecdi/imports/a.png",
	})

	outStr := strings.Join(out.lines, "\n")
	for _, cid := range []string{`"client_id":"p1"`, `"client_id":"p2"`, `"client_id":"p3"`} {
		if !strings.Contains(outStr, cid) {
			t.Fatalf("expected error with %s, got:\n%s", cid, outStr)
		}
	}
	if s.st() != wire.StateIdle {
		t.Fatalf("expected session state to remain idle, got %s", s.st())
	}
}

func TestMaskHistory_FoldsOldUserImages(t *testing.T) {
	mkImg := func(p string) chatImage {
		return chatImage{
			MIMEType:   "image/png",
			Base64Data: strings.Repeat("A", 4096),
			Path:       p,
		}
	}
	hist := []chatMessage{
		{Role: "user", Content: "turn 1", Images: []chatImage{mkImg(".ecdi/imports/1.png")}},
		{Role: "assistant", Content: "ok 1"},
		{Role: "user", Content: "turn 2", Images: []chatImage{mkImg(".ecdi/imports/2.png")}},
		{Role: "assistant", Content: "ok 2"},
		{Role: "user", Content: "turn 3", Images: []chatImage{mkImg(".ecdi/imports/3.png")}},
		{Role: "assistant", Content: "ok 3"},
	}
	out, stats := maskHistory(hist, 2)
	if len(out[0].Images) != 0 {
		t.Fatalf("expected oldest user image turn to be folded, got %d images", len(out[0].Images))
	}
	if !strings.Contains(out[0].Content, ".ecdi/imports/1.png") {
		t.Fatalf("expected folded user message to keep path note, got %q", out[0].Content)
	}
	if len(out[2].Images) != 1 || len(out[4].Images) != 1 {
		t.Fatalf("expected last 2 user image turns to retain Images")
	}
	if stats.BytesSaved != 4096 {
		t.Fatalf("expected BytesSaved=4096, got %d", stats.BytesSaved)
	}
}

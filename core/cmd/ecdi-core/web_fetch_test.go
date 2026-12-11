package main

import (
	"context"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/netip"
	"strings"
	"sync/atomic"
	"testing"
	"time"

	"ecdi-fake-core/internal/wire"
)

func TestWebFetch_SSRFStaticBlocked(t *testing.T) {
	badURLs := []string{
		"",
		"file:///etc/passwd",
		"ftp://example.com/a.txt",
		"https://user:pass@example.com/",
		"http://localhost/admin",
		"http://sub.localhost/",
		"http://printer.local/",
		"http://service.internal/",
		"http://metadata.google.internal/computeMetadata/v1/",
		"http://127.0.0.1:8080/",
		"http://10.0.0.1/",
		"http://172.16.0.1/",
		"http://192.168.1.1/",
		"http://169.254.169.254/latest/meta-data/",
		"http://100.64.0.1/",
		"http://100.100.100.200/",
		"http://[::1]/",
		"http://[fe80::1]/",
		"http://[fc00::1]/",
		"http://[::ffff:127.0.0.1]/",
		"http://[::ffff:169.254.169.254]/",
		"http://0.0.0.0/",
	}
	for _, u := range badURLs {
		res := executeTool("web_fetch", map[string]any{"url": u}, t.TempDir())
		if res.OK {
			t.Errorf("URL %q 应被静态 SSRF 校验拒绝，却返回 OK: %s", u, res.Output)
		}
	}
}

func TestWebFetch_DNSResolutionSSRFBlocked(t *testing.T) {
	origLookup := webFetchLookupIP
	t.Cleanup(func() { webFetchLookupIP = origLookup })

	cases := []struct {
		name  string
		addrs []netip.Addr
	}{
		{"private-v4", []netip.Addr{netip.MustParseAddr("10.0.0.5")}},
		{"metadata-v4", []netip.Addr{netip.MustParseAddr("169.254.169.254")}},
		{"mixed-public-and-private", []netip.Addr{
			netip.MustParseAddr("93.184.216.34"),
			netip.MustParseAddr("192.168.1.10"),
		}},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			webFetchLookupIP = func(ctx context.Context, host string) ([]netip.Addr, error) {
				return tc.addrs, nil
			}
			res := executeTool("web_fetch", map[string]any{"url": "https://rebind.example.com/"}, t.TempDir())
			if res.OK {
				t.Fatalf("DNS 解析到内网 IP 时应拒绝，got OK: %s", res.Output)
			}
			if !strings.Contains(res.Output, "非公网 IP") {
				t.Fatalf("错误信息应说明非公网 IP 拦截，got: %s", res.Output)
			}
		})
	}
}

func TestWebFetch_RedirectSSRFAndLoop(t *testing.T) {
	origAllow := webFetchAllowPrivateForTest
	webFetchAllowPrivateForTest = true
	t.Cleanup(func() { webFetchAllowPrivateForTest = origAllow })

	var hops atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/to-internal":
			// 临时恢复严格校验以验证重定向目标被拦截
			webFetchAllowPrivateForTest = false
			http.Redirect(w, r, "http://127.0.0.1:80/secret", http.StatusFound)
		case "/loop":
			n := hops.Add(1)
			http.Redirect(w, r, fmt.Sprintf("/loop?n=%d", n), http.StatusFound)
		default:
			w.WriteHeader(http.StatusOK)
		}
	}))
	defer srv.Close()

	res1 := executeTool("web_fetch", map[string]any{"url": srv.URL + "/to-internal"}, t.TempDir())
	if res1.OK {
		t.Fatalf("重定向到内网 IP 应被拒绝，got OK: %s", res1.Output)
	}

	webFetchAllowPrivateForTest = true
	res2 := executeTool("web_fetch", map[string]any{"url": srv.URL + "/loop"}, t.TempDir())
	if res2.OK || !strings.Contains(res2.Output, "重定向次数超过上限") {
		t.Fatalf("超过 5 跳重定向应失败并提示上限，got ok=%v out=%s", res2.OK, res2.Output)
	}
}

func TestWebFetch_HTMLCleanAndRaw(t *testing.T) {
	origAllow := webFetchAllowPrivateForTest
	webFetchAllowPrivateForTest = true
	t.Cleanup(func() { webFetchAllowPrivateForTest = origAllow })

	page := `<!DOCTYPE html>
<html>
<head>
  <title>Test &amp; Docs</title>
  <style>.hidden{display:none}</style>
  <script>console.log("secret_script");</script>
</head>
<body>
  <!-- secret_comment -->
  <svg><text>ignored_svg</text></svg>
  <h1>Main Heading</h1>
  <p>Hello &lt;world&gt;&nbsp;!</p>
  <ul><li>Item 1</li><li>Item 2</li></ul>
  <pre>func main() {
    println("hi")
}</pre>
</body>
</html>`

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/html; charset=utf-8")
		_, _ = w.Write([]byte(page))
	}))
	defer srv.Close()

	res := executeTool("web_fetch", map[string]any{"url": srv.URL}, t.TempDir())
	if !res.OK {
		t.Fatalf("抓取失败：%s", res.Output)
	}
	for _, want := range []string{"Title: Test & Docs", "# Main Heading", "Hello <world> !", "- Item 1", "- Item 2", "func main() {"} {
		if !strings.Contains(res.Output, want) {
			t.Errorf("清洗后输出缺少 %q，got:\n%s", want, res.Output)
		}
	}
	for _, banned := range []string{"secret_script", "display:none", "secret_comment", "ignored_svg"} {
		if strings.Contains(res.Output, banned) {
			t.Errorf("清洗后输出不应包含 %q，got:\n%s", banned, res.Output)
		}
	}

	rawRes := executeTool("web_fetch", map[string]any{"url": srv.URL, "raw": true}, t.TempDir())
	if !rawRes.OK || !strings.Contains(rawRes.Output, "<h1>Main Heading</h1>") {
		t.Fatalf("raw=true 应保留原始 HTML，got ok=%v out=%s", rawRes.OK, rawRes.Output)
	}
}

func TestWebFetch_ContentTypesAndErrors(t *testing.T) {
	origAllow := webFetchAllowPrivateForTest
	webFetchAllowPrivateForTest = true
	t.Cleanup(func() { webFetchAllowPrivateForTest = origAllow })

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/json":
			w.Header().Set("Content-Type", "application/json")
			_, _ = w.Write([]byte(`{"ok":true,"msg":"hello"}`))
		case "/png":
			w.Header().Set("Content-Type", "image/png")
			_, _ = w.Write([]byte{0x89, 'P', 'N', 'G', 0x00})
		case "/nul":
			w.Header().Set("Content-Type", "text/plain")
			_, _ = w.Write([]byte("abc\x00def"))
		case "/404":
			w.Header().Set("Content-Type", "text/html")
			w.WriteHeader(http.StatusNotFound)
			_, _ = w.Write([]byte("<html><body><h1>Not Found</h1></body></html>"))
		}
	}))
	defer srv.Close()

	if r := executeTool("web_fetch", map[string]any{"url": srv.URL + "/json"}, t.TempDir()); !r.OK || !strings.Contains(r.Output, `"ok":true`) {
		t.Fatalf("JSON 应正常返回，got ok=%v out=%s", r.OK, r.Output)
	}
	if r := executeTool("web_fetch", map[string]any{"url": srv.URL + "/png"}, t.TempDir()); r.OK || !strings.Contains(r.Output, "不支持的响应类型") {
		t.Fatalf("image/png 应被拒绝，got ok=%v out=%s", r.OK, r.Output)
	}
	if r := executeTool("web_fetch", map[string]any{"url": srv.URL + "/nul"}, t.TempDir()); r.OK || !strings.Contains(r.Output, "NUL") {
		t.Fatalf("含 NUL 字节应被拒绝，got ok=%v out=%s", r.OK, r.Output)
	}
	if r := executeTool("web_fetch", map[string]any{"url": srv.URL + "/404"}, t.TempDir()); r.OK || !strings.Contains(r.Output, "HTTP 404") {
		t.Fatalf("404 应返回 OK=false 且含 HTTP 404，got ok=%v out=%s", r.OK, r.Output)
	}
}

func TestWebFetch_TruncationAndCancel(t *testing.T) {
	origAllow := webFetchAllowPrivateForTest
	webFetchAllowPrivateForTest = true
	t.Cleanup(func() { webFetchAllowPrivateForTest = origAllow })

	bigBody := strings.Repeat("a", 3000)
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/big":
			w.Header().Set("Content-Type", "text/plain")
			_, _ = w.Write([]byte(bigBody))
		case "/slow":
			select {
			case <-r.Context().Done():
			case <-time.After(5 * time.Second):
			}
		}
	}))
	defer srv.Close()

	res := executeTool("web_fetch", map[string]any{"url": srv.URL + "/big", "max_chars": 500}, t.TempDir())
	if !res.OK || !strings.Contains(res.Output, "内容已截断") || !strings.Contains(res.Output, "max_chars=500") {
		t.Fatalf("超长正文应显式标注截断，got ok=%v out=%s", res.OK, res.Output)
	}

	ctx, cancel := context.WithCancel(context.Background())
	go func() {
		time.Sleep(80 * time.Millisecond)
		cancel()
	}()
	start := time.Now()
	cRes := toolWebFetch(ctx, map[string]any{"url": srv.URL + "/slow", "timeout_seconds": 10})
	if cRes.OK || !strings.Contains(cRes.Output, "取消") {
		t.Fatalf("cancel 应中断请求并返回取消提示，got ok=%v out=%s", cRes.OK, cRes.Output)
	}
	if time.Since(start) > 2*time.Second {
		t.Fatalf("cancel 响应过慢：%s", time.Since(start))
	}
}

func TestWebFetch_GBKDecode(t *testing.T) {
	origAllow := webFetchAllowPrivateForTest
	origGBK := gbkDecode
	webFetchAllowPrivateForTest = true
	gbkDecode = func(b []byte) (string, bool) {
		return "中文GBK页面", true
	}
	t.Cleanup(func() {
		webFetchAllowPrivateForTest = origAllow
		gbkDecode = origGBK
	})

	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "text/plain")
		_, _ = w.Write([]byte{0xD6, 0xD0, 0xCE, 0xC4}) // 非 UTF-8 字节触发 gbkDecode
	}))
	defer srv.Close()

	res := executeTool("web_fetch", map[string]any{"url": srv.URL}, t.TempDir())
	if !res.OK || !strings.Contains(res.Output, "中文GBK页面") {
		t.Fatalf("GBK 字节应经 decodeProcessOutput 解码，got ok=%v out=%s", res.OK, res.Output)
	}
}

func TestWebFetch_SessionAskAndGate(t *testing.T) {
	origAllow := webFetchAllowPrivateForTest
	webFetchAllowPrivateForTest = true
	t.Cleanup(func() { webFetchAllowPrivateForTest = origAllow })

	var hits atomic.Int32
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		hits.Add(1)
		w.Header().Set("Content-Type", "text/html")
		_, _ = w.Write([]byte("<title>OK</title><p>Fetched</p>"))
	}))
	defer srv.Close()

	// 1. 允许路径：发 ask（带 detail.tool == "web_fetch"），允许后执行
	s, col, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	answerCh := make(chan wire.GuiMsg, 1)
	go func() {
		for {
			for _, m := range parseAll(t, col) {
				if m["t"] == "ask" {
					id, _ := m["id"].(string)
					det, _ := m["detail"].(map[string]any)
					if det["tool"] != "web_fetch" {
						t.Errorf("ask.detail.tool 应为 web_fetch，got %v", det["tool"])
					}
					answerCh <- wire.GuiMsg{T: "answer", ID: id, Choice: "allow"}
					return
				}
			}
			time.Sleep(5 * time.Millisecond)
		}
	}()
	s.runToolCall(t.Context(), aggregatedCall{
		ID:        "c1",
		Name:      "web_fetch",
		Arguments: fmt.Sprintf(`{"url":%q}`, srv.URL),
	}, answerCh)
	if hits.Load() != 1 {
		t.Fatalf("允许后应命中一次 HTTP，got %d", hits.Load())
	}

	// 2. 拒绝路径：不发起 HTTP 请求
	s2, col2, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	answerCh2 := make(chan wire.GuiMsg, 1)
	go func() {
		for {
			for _, m := range parseAll(t, col2) {
				if m["t"] == "ask" {
					id, _ := m["id"].(string)
					answerCh2 <- wire.GuiMsg{T: "answer", ID: id, Choice: "deny"}
					return
				}
			}
			time.Sleep(5 * time.Millisecond)
		}
	}()
	s2.runToolCall(t.Context(), aggregatedCall{
		ID:        "c2",
		Name:      "web_fetch",
		Arguments: fmt.Sprintf(`{"url":%q}`, srv.URL),
	}, answerCh2)
	if hits.Load() != 1 {
		t.Fatalf("拒绝后不得发起 HTTP 请求，got hits=%d", hits.Load())
	}

	// 3. SSRF 地址在 ask 门前直接拦截，不发 ask
	webFetchAllowPrivateForTest = false
	s3, col3, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	s3.runToolCall(t.Context(), aggregatedCall{
		ID:        "c3",
		Name:      "web_fetch",
		Arguments: `{"url":"http://127.0.0.1:8080/"}`,
	}, make(chan wire.GuiMsg, 1))
	for _, m := range parseAll(t, col3) {
		if m["t"] == "ask" {
			t.Fatal("SSRF URL 应在 ask 门前直接拦截，不得发 ask")
		}
	}
}

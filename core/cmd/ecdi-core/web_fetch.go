// web_fetch.go —— 零依赖网页正文抓取（路线 B，2026-12-09）。
//
// 安全边界：
//   1. 纯 Go 标准库（net/http + net/netip + html.UnescapeString），不引入任何外部依赖；
//   2. 本地预校验（parseWebFetchArgs / validateWebFetchURL）只做语法与字面 IP/主机名检查，
//      绝不在 ask 门之前发起 DNS 解析；
//   3. 真正拨号时在 DialContext 内解析 DNS、逐一校验所有返回的 IP（含 IPv4-mapped IPv6），
//      任一 IP 命中内网/回环/链路本地/保留段即 fail-closed 拒绝，并直接拨号已校验 IP 防止 DNS rebinding；
//   4. 重定向最多 5 跳，每跳经 CheckRedirect 重新走 validateWebFetchURL；Proxy 置 nil 防代理绕过；
//   5. 仅接受文本类 Content-Type，下载上限 2MB，输出按 rune 截断并显式标注。
package main

import (
	"context"
	"errors"
	"fmt"
	"html"
	"io"
	"mime"
	"net"
	"net/http"
	"net/netip"
	"net/url"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"
)

const (
	webFetchDefaultTimeoutS  = 15
	webFetchMaxTimeoutS      = 30
	webFetchDialTimeout      = 8 * time.Second
	webFetchMaxRedirects     = 5
	webFetchMaxBodyBytes     = 2 << 20 // 2 MiB
	webFetchDefaultMaxChars  = 20000
	webFetchMinMaxChars      = 500
	webFetchMaxMaxChars      = 40000
	webFetchMaxURLLen        = 4096
	webFetchErrorSnippetRunes = 500
	webFetchUserAgent        = "ecdi-core/0.7 (web_fetch)"
)

var (
	webFetchAllowPrivateForTest bool
	webFetchLookupIP            = defaultWebFetchLookupIP
)

func defaultWebFetchLookupIP(ctx context.Context, host string) ([]netip.Addr, error) {
	return net.DefaultResolver.LookupNetIP(ctx, "ip", host)
}

var blockedIPPrefixes = func() []netip.Prefix {
	cidrs := []string{
		"0.0.0.0/8",
		"100.64.0.0/10",
		"192.0.0.0/24",
		"192.0.2.0/24",
		"198.18.0.0/15",
		"198.51.100.0/24",
		"203.0.113.0/24",
		"240.0.0.0/4",
		"64:ff9b::/96",
		"64:ff9b:1::/48",
		"100::/64",
		"2001:db8::/32",
	}
	out := make([]netip.Prefix, 0, len(cidrs))
	for _, c := range cidrs {
		out = append(out, netip.MustParsePrefix(c))
	}
	return out
}()

type webFetchReq struct {
	URL            string
	MaxChars       int
	TimeoutSeconds int
	Raw            bool
}

func parseWebFetchArgs(args map[string]any) (webFetchReq, error) {
	var req webFetchReq
	rawURL, ok := args["url"].(string)
	if !ok {
		return req, fmt.Errorf("缺少 url 参数")
	}
	if strings.ContainsAny(rawURL, "\r\n\x00") {
		return req, fmt.Errorf("url 包含非法控制字符")
	}
	u := strings.TrimSpace(rawURL)
	if u == "" {
		return req, fmt.Errorf("url 不能为空")
	}
	if len(u) > webFetchMaxURLLen {
		return req, fmt.Errorf("url 过长（上限 %d 字节）", webFetchMaxURLLen)
	}
	if err := validateWebFetchURL(u); err != nil {
		return req, err
	}
	req.URL = u

	maxChars, hasMax, okMax := intArg(args, "max_chars")
	if !okMax {
		return req, fmt.Errorf("max_chars 必须是整数")
	}
	if !hasMax {
		maxChars = webFetchDefaultMaxChars
	} else {
		if maxChars < webFetchMinMaxChars {
			maxChars = webFetchMinMaxChars
		}
		if maxChars > webFetchMaxMaxChars {
			maxChars = webFetchMaxMaxChars
		}
	}
	req.MaxChars = maxChars

	timeoutS, hasTimeout, okTimeout := intArg(args, "timeout_seconds")
	if !okTimeout {
		return req, fmt.Errorf("timeout_seconds 必须是整数")
	}
	if !hasTimeout || timeoutS <= 0 {
		timeoutS = webFetchDefaultTimeoutS
	} else if timeoutS > webFetchMaxTimeoutS {
		timeoutS = webFetchMaxTimeoutS
	}
	req.TimeoutSeconds = timeoutS

	if rawVal, exists := args["raw"]; exists && rawVal != nil {
		b, ok := rawVal.(bool)
		if !ok {
			return req, fmt.Errorf("raw 必须是布尔值")
		}
		req.Raw = b
	}
	return req, nil
}

// validateWebFetchURL：纯本地语法与字面主机/IP 校验（不发起 DNS 解析）。
func validateWebFetchURL(rawURL string) error {
	u, err := url.Parse(rawURL)
	if err != nil {
		return fmt.Errorf("url 格式无效：%v", err)
	}
	scheme := strings.ToLower(u.Scheme)
	if scheme != "http" && scheme != "https" {
		return fmt.Errorf("仅支持 http / https 协议（收到 %q）", u.Scheme)
	}
	if u.User != nil {
		return fmt.Errorf("url 不允许包含用户名或密码凭据")
	}
	host := u.Hostname()
	if host == "" {
		return fmt.Errorf("url 缺少主机名")
	}
	if !webFetchAllowPrivateForTest {
		if isBlockedHost(host) {
			return fmt.Errorf("禁止访问受限主机名：%s", host)
		}
		if addr, err := netip.ParseAddr(host); err == nil {
			if isBlockedAddr(addr) {
				return fmt.Errorf("禁止访问非公网 IP 地址：%s", addr.String())
			}
		}
	}
	return nil
}

func isBlockedHost(host string) bool {
	h := strings.TrimRight(strings.ToLower(strings.TrimSpace(host)), ".")
	if h == "" || h == "localhost" || h == "metadata.google.internal" || h == "metadata.goog" {
		return true
	}
	for _, sfx := range []string{".localhost", ".local", ".internal", ".home.arpa"} {
		if strings.HasSuffix(h, sfx) {
			return true
		}
	}
	return false
}

func isBlockedAddr(addr netip.Addr) bool {
	if !addr.IsValid() || addr.Zone() != "" {
		return true
	}
	addr = addr.Unmap()
	if !addr.IsGlobalUnicast() || addr.IsPrivate() {
		return true
	}
	for _, pfx := range blockedIPPrefixes {
		if pfx.Contains(addr) {
			return true
		}
	}
	return false
}

func newWebFetchClient(timeoutS int) *http.Client {
	dialer := &net.Dialer{Timeout: webFetchDialTimeout}
	tr := &http.Transport{
		Proxy:                 nil,
		TLSHandshakeTimeout:   webFetchDialTimeout,
		ResponseHeaderTimeout: time.Duration(timeoutS) * time.Second,
		DisableKeepAlives:     true,
		DialContext: func(ctx context.Context, network, address string) (net.Conn, error) {
			host, port, err := net.SplitHostPort(address)
			if err != nil {
				return nil, err
			}
			var addrs []netip.Addr
			if addr, err := netip.ParseAddr(host); err == nil {
				if !webFetchAllowPrivateForTest && isBlockedAddr(addr) {
					return nil, fmt.Errorf("禁止访问非公网 IP 地址：%s", addr.String())
				}
				addrs = []netip.Addr{addr.Unmap()}
			} else {
				if !webFetchAllowPrivateForTest && isBlockedHost(host) {
					return nil, fmt.Errorf("禁止访问受限主机名：%s", host)
				}
				resolved, err := webFetchLookupIP(ctx, host)
				if err != nil {
					return nil, fmt.Errorf("DNS 解析失败：%w", err)
				}
				if len(resolved) == 0 {
					return nil, fmt.Errorf("DNS 解析未返回任何 IP：%s", host)
				}
				for _, ip := range resolved {
					if !webFetchAllowPrivateForTest && isBlockedAddr(ip) {
						return nil, fmt.Errorf("禁止访问解析到非公网 IP（%s）的主机：%s", ip.Unmap().String(), host)
					}
					addrs = append(addrs, ip.Unmap())
				}
			}
			var lastErr error
			for _, ip := range addrs {
				conn, err := dialer.DialContext(ctx, network, net.JoinHostPort(ip.String(), port))
				if err == nil {
					return conn, nil
				}
				lastErr = err
			}
			if lastErr == nil {
				lastErr = fmt.Errorf("无法连接到 %s", address)
			}
			return nil, lastErr
		},
	}
	return &http.Client{
		Transport: tr,
		CheckRedirect: func(req *http.Request, via []*http.Request) error {
			if len(via) >= webFetchMaxRedirects {
				return fmt.Errorf("重定向次数超过上限（%d 次）", webFetchMaxRedirects)
			}
			if err := validateWebFetchURL(req.URL.String()); err != nil {
				return fmt.Errorf("重定向目标被拒绝：%w", err)
			}
			req.Header.Set("User-Agent", webFetchUserAgent)
			return nil
		},
	}
}

func isAllowedFetchMediaType(mt string) bool {
	if mt == "" {
		return true
	}
	if strings.HasPrefix(mt, "text/") {
		return true
	}
	switch mt {
	case "application/json", "application/xml", "application/javascript",
		"application/x-javascript", "application/ecmascript",
		"application/yaml", "application/x-yaml", "application/toml":
		return true
	}
	return strings.HasSuffix(mt, "+json") || strings.HasSuffix(mt, "+xml")
}

func decodeWebBody(raw []byte) string {
	if len(raw) >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF {
		raw = raw[3:]
	}
	if utf8.Valid(raw) {
		return string(raw)
	}
	return decodeProcessOutput(raw)
}

func toolWebFetch(ctx context.Context, args map[string]any) toolResult {
	reqArgs, err := parseWebFetchArgs(args)
	if err != nil {
		return toolResult{OK: false, Output: "web_fetch 参数无效：" + err.Error()}
	}

	reqCtx, cancel := context.WithTimeout(ctx, time.Duration(reqArgs.TimeoutSeconds)*time.Second)
	defer cancel()

	httpReq, err := http.NewRequestWithContext(reqCtx, http.MethodGet, reqArgs.URL, nil)
	if err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("构造请求失败：%v", err)}
	}
	httpReq.Header.Set("User-Agent", webFetchUserAgent)
	httpReq.Header.Set("Accept", "text/html,application/xhtml+xml,text/markdown,text/plain,application/json;q=0.9,*/*;q=0.1")

	client := newWebFetchClient(reqArgs.TimeoutSeconds)
	resp, err := client.Do(httpReq)
	if err != nil {
		if ctx.Err() != nil {
			return toolResult{OK: false, Output: "（用户取消）"}
		}
		if errors.Is(reqCtx.Err(), context.DeadlineExceeded) {
			return toolResult{OK: false, Output: fmt.Sprintf("web_fetch 请求超时（%d 秒）：%s", reqArgs.TimeoutSeconds, reqArgs.URL)}
		}
		return toolResult{OK: false, Output: fmt.Sprintf("web_fetch 请求失败：%v", err)}
	}
	defer resp.Body.Close()

	ctHeader := strings.TrimSpace(resp.Header.Get("Content-Type"))
	mediaType := ""
	if ctHeader != "" {
		if mt, _, perr := mime.ParseMediaType(ctHeader); perr == nil {
			mediaType = strings.ToLower(mt)
		}
	}
	if !isAllowedFetchMediaType(mediaType) {
		return toolResult{OK: false, Output: fmt.Sprintf("不支持的响应类型 %q（web_fetch 仅支持文本/HTML/JSON/XML）", mediaType)}
	}

	raw, err := io.ReadAll(io.LimitReader(resp.Body, webFetchMaxBodyBytes+1))
	if err != nil {
		if ctx.Err() != nil {
			return toolResult{OK: false, Output: "（用户取消）"}
		}
		if errors.Is(reqCtx.Err(), context.DeadlineExceeded) {
			return toolResult{OK: false, Output: fmt.Sprintf("web_fetch 读取响应超时（%d 秒）：%s", reqArgs.TimeoutSeconds, reqArgs.URL)}
		}
		return toolResult{OK: false, Output: fmt.Sprintf("读取响应失败：%v", err)}
	}
	bodyTruncated := len(raw) > webFetchMaxBodyBytes
	if bodyTruncated {
		raw = raw[:webFetchMaxBodyBytes]
	}
	if hasNUL(raw) {
		return toolResult{OK: false, Output: "响应疑似二进制内容（含 NUL 字节），web_fetch 只处理文本"}
	}

	decoded := decodeWebBody(raw)
	isHTML := mediaType == "text/html" || mediaType == "application/xhtml+xml"
	if mediaType == "" {
		isHTML = strings.HasPrefix(http.DetectContentType(raw), "text/html")
	}

	if resp.StatusCode < 200 || resp.StatusCode >= 300 {
		snippet := decoded
		if isHTML {
			_, snippet = extractHTMLText(decoded)
		}
		snippet = clipRunes(strings.TrimSpace(snippet), webFetchErrorSnippetRunes)
		if snippet == "" {
			return toolResult{OK: false, Output: fmt.Sprintf("HTTP %d（%s）", resp.StatusCode, resp.Request.URL.String())}
		}
		return toolResult{OK: false, Output: fmt.Sprintf("HTTP %d（%s）\n%s", resp.StatusCode, resp.Request.URL.String(), snippet)}
	}

	var title, text string
	if isHTML && !reqArgs.Raw {
		title, text = extractHTMLText(decoded)
	} else {
		text = decoded
	}

	runes := []rune(text)
	charsTruncated := len(runes) > reqArgs.MaxChars
	if charsTruncated {
		text = string(runes[:reqArgs.MaxChars])
	}

	var out strings.Builder
	fmt.Fprintf(&out, "URL: %s\n", reqArgs.URL)
	if finalURL := resp.Request.URL.String(); finalURL != "" && finalURL != reqArgs.URL {
		fmt.Fprintf(&out, "Final-URL: %s\n", finalURL)
	}
	fmt.Fprintf(&out, "Status: %d\n", resp.StatusCode)
	if ctHeader != "" {
		fmt.Fprintf(&out, "Content-Type: %s\n", ctHeader)
	}
	if title != "" {
		fmt.Fprintf(&out, "Title: %s\n", title)
	}
	out.WriteByte('\n')
	out.WriteString(text)

	if bodyTruncated || charsTruncated {
		out.WriteString("\n\n[内容已截断：")
		if bodyTruncated {
			fmt.Fprintf(&out, "原始响应超过 %d 字节上限", webFetchMaxBodyBytes)
		}
		if bodyTruncated && charsTruncated {
			out.WriteString("；")
		}
		if charsTruncated {
			fmt.Fprintf(&out, "正文超过 max_chars=%d 字符上限（总计 %d 字符）", reqArgs.MaxChars, len(runes))
		}
		out.WriteString("]")
	}
	return toolResult{OK: true, Output: out.String()}
}

// ── 零依赖状态机 HTML 清洗器 ──────────────────────────────────────

func extractHTMLText(src string) (title string, text string) {
	var out strings.Builder
	var titleBuf strings.Builder
	skipDepth := map[string]int{
		"head":     0,
		"noscript": 0,
		"template": 0,
		"svg":      0,
		"iframe":   0,
		"canvas":   0,
	}
	inTitle := false
	inPre := false
	rowHasCell := false

	inSkippedSubtree := func() bool {
		for _, d := range skipDepth {
			if d > 0 {
				return true
			}
		}
		return false
	}

	writeText := func(seg string) {
		if seg == "" {
			return
		}
		decoded := html.UnescapeString(seg)
		if inTitle {
			titleBuf.WriteString(decoded)
			return
		}
		if inSkippedSubtree() {
			return
		}
		if inPre {
			out.WriteString(decoded)
			return
		}
		decoded = strings.ReplaceAll(decoded, "\u00a0", " ")
		out.WriteString(decoded)
	}

	i := 0
	n := len(src)
	for i < n {
		lt := strings.IndexByte(src[i:], '<')
		if lt < 0 {
			writeText(src[i:])
			break
		}
		if lt > 0 {
			writeText(src[i : i+lt])
			i += lt
		}
		// src[i] == '<'
		if i+4 <= n && src[i:i+4] == "<!--" {
			end := strings.Index(src[i+4:], "-->")
			if end < 0 {
				break
			}
			i = i + 4 + end + 3
			continue
		}
		if i+2 <= n && (src[i+1] == '!' || src[i+1] == '?') {
			end := strings.IndexByte(src[i+2:], '>')
			if end < 0 {
				break
			}
			i = i + 2 + end + 1
			continue
		}

		gt := findTagEnd(src, i+1)
		if gt < 0 {
			writeText(src[i:])
			break
		}
		rawTag := strings.TrimSpace(src[i+1 : gt])
		i = gt + 1
		if rawTag == "" {
			continue
		}

		closing := false
		if rawTag[0] == '/' {
			closing = true
			rawTag = strings.TrimSpace(rawTag[1:])
		}
		selfClosing := false
		if strings.HasSuffix(rawTag, "/") {
			selfClosing = true
			rawTag = strings.TrimSpace(rawTag[:len(rawTag)-1])
		}
		tagName := rawTag
		if sp := strings.IndexAny(rawTag, " \t\r\n/"); sp >= 0 {
			tagName = rawTag[:sp]
		}
		tagName = strings.ToLower(tagName)
		if tagName == "" {
			continue
		}

		if !closing && !selfClosing && (tagName == "script" || tagName == "style") {
			i = skipUntilClosingTag(src, i, tagName)
			continue
		}

		if tagName == "title" {
			if !closing && !selfClosing {
				inTitle = true
			} else if closing {
				inTitle = false
			}
			continue
		}

		if _, tracked := skipDepth[tagName]; tracked {
			if !closing && !selfClosing {
				skipDepth[tagName]++
			} else if closing && skipDepth[tagName] > 0 {
				skipDepth[tagName]--
			}
			continue
		}

		if inSkippedSubtree() {
			continue
		}

		switch tagName {
		case "br":
			out.WriteByte('\n')
		case "hr":
			out.WriteString("\n---\n")
		case "pre":
			if !closing && !selfClosing {
				out.WriteString("\n```\n")
				inPre = true
			} else if closing {
				if !strings.HasSuffix(out.String(), "\n") {
					out.WriteByte('\n')
				}
				out.WriteString("```\n")
				inPre = false
			}
		case "h1", "h2", "h3", "h4", "h5", "h6":
			if !closing && !selfClosing {
				level := int(tagName[1] - '0')
				out.WriteByte('\n')
				out.WriteString(strings.Repeat("#", level))
				out.WriteByte(' ')
			} else if closing {
				out.WriteByte('\n')
			}
		case "li":
			if !closing && !selfClosing {
				out.WriteString("\n- ")
			} else if closing {
				out.WriteByte('\n')
			}
		case "tr":
			if !closing && !selfClosing {
				rowHasCell = false
				out.WriteByte('\n')
			} else if closing {
				out.WriteByte('\n')
				rowHasCell = false
			}
		case "td", "th":
			if !closing && !selfClosing {
				if rowHasCell {
					out.WriteString(" | ")
				}
				rowHasCell = true
			}
		case "p", "div", "section", "article", "main", "header", "footer", "nav",
			"blockquote", "dt", "dd", "ul", "ol", "table":
			out.WriteByte('\n')
		}
	}

	title = normalizeInlineWhitespace(titleBuf.String())
	text = normalizeExtractedText(out.String())
	return title, text
}

func findTagEnd(src string, start int) int {
	var quote byte
	for i := start; i < len(src); i++ {
		c := src[i]
		if quote != 0 {
			if c == quote {
				quote = 0
			}
			continue
		}
		if c == '"' || c == '\'' {
			quote = c
			continue
		}
		if c == '>' {
			return i
		}
	}
	return -1
}

func skipUntilClosingTag(src string, start int, tagName string) int {
	target := "</" + tagName
	tLen := len(target)
	for i := start; i+tLen <= len(src); i++ {
		if strings.EqualFold(src[i:i+tLen], target) {
			j := i + tLen
			for j < len(src) && (src[j] == ' ' || src[j] == '\t' || src[j] == '\r' || src[j] == '\n') {
				j++
			}
			if j < len(src) && src[j] == '>' {
				return j + 1
			}
		}
	}
	return len(src)
}

func normalizeInlineWhitespace(s string) string {
	fields := strings.Fields(strings.ReplaceAll(s, "\u00a0", " "))
	return strings.Join(fields, " ")
}

func normalizeExtractedText(s string) string {
	s = strings.ReplaceAll(s, "\r\n", "\n")
	s = strings.ReplaceAll(s, "\r", "\n")
	lines := strings.Split(s, "\n")
	out := make([]string, 0, len(lines))
	inFence := false
	blankRun := 0

	for _, line := range lines {
		trimmed := strings.TrimSpace(line)
		if trimmed == "```" {
			inFence = !inFence
			blankRun = 0
			out = append(out, trimmed)
			continue
		}
		if inFence {
			out = append(out, strings.TrimRightFunc(line, unicode.IsSpace))
			continue
		}
		collapsed := collapseSpaces(trimmed)
		if collapsed == "" {
			blankRun++
			if blankRun <= 1 && len(out) > 0 {
				out = append(out, "")
			}
			continue
		}
		blankRun = 0
		out = append(out, collapsed)
	}
	for len(out) > 0 && out[len(out)-1] == "" {
		out = out[:len(out)-1]
	}
	return strings.Join(out, "\n")
}

func collapseSpaces(s string) string {
	if s == "" {
		return ""
	}
	var b strings.Builder
	b.Grow(len(s))
	inSpace := false
	for _, r := range s {
		if r == ' ' || r == '\t' {
			if !inSpace {
				b.WriteByte(' ')
				inSpace = true
			}
			continue
		}
		inSpace = false
		b.WriteRune(r)
	}
	return b.String()
}

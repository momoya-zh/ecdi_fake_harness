// diff.go —— ask 提案卡的 unified diff 计算（2026-11-05，协议 v5 §3.6 可选 detail）。
//
// 为什么 diff 由 core 算而不是 GUI：① 当前磁盘内容只有 core 知道（GUI 只看到
// args——「新内容」，没有「旧内容」）；② 2MB 的整文件内容不该为了审阅进 GUI
// 进程；③ GUI 侧没有 diff 库，为它写一个等于把同一逻辑维护两份。
//
// ★ 本文件是**只读**路径：write_file 的旧内容在**批准之前**读（审阅时刻看到的
//   必须就是将要发生的事），真正的写入仍在 ask 门之后（tools.go toolWriteFile）。
//
// 规模策略（不掩盖）：
//   - 公共前/后缀先整表修剪（O(n)，正确无窗口）——代码改动几乎总是落在小中段；
//   - 中段任一侧超 diffLCSWindow ⇒ **不做**行对齐（O(n·m) 会把审批卡死），
//     改为「两侧头部 + 截断标注」的粗展示——诚实标注，不假装对齐了；
//   - 产出超 diffMaxLines ⇒ 截断 + 标注。所有截断都显式，静默截断会让
//     审阅者拿着半份 diff 批一个没看全的提案（tools.go 头注同族纪律）。
package main

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sort"
	"strings"
)

const (
	diffMaxLines    = 400  // detail.diff 产出行数上限
	diffContext     = 3    // hunk 上下文行数
	diffLCSWindow   = 1500 // 中段超此行数不做 LCS（粗展示）
	diffCoarseLines = 60   // 粗展示每侧头部行数
)

// unifiedDiff：行级 unified diff 的 **hunk 体**（不含 `---`/`+++` 头——路径由
// 调用方拼）。两文本逐行相同 ⇒ 返回空串（调用方显示「内容无变化」）。
func unifiedDiff(oldText, newText string) string {
	body, _, _ := unifiedDiffWithStats(oldText, newText)
	return body
}

// unifiedDiffWithStats：行级 unified diff 的 **hunk 体** + 精确增删行数统计。
// 即使输出超过 diffMaxLines 被截断，added/removed 仍按全量差异统计。
func unifiedDiffWithStats(oldText, newText string) (string, int, int) {
	a, b := splitLines(oldText), splitLines(newText)

	// 公共前/后缀**整表**修剪（O(n)）定位差异区；随后**收回 diffContext 行**
	// 作为 hunk 的上下文——审阅者需要改动点前后的原文，剪光了就没有上下文可示。
	p, sfx := 0, 0
	for p < len(a) && p < len(b) && a[p] == b[p] {
		p++
	}
	for sfx < len(a)-p && sfx < len(b)-p && a[len(a)-1-sfx] == b[len(b)-1-sfx] {
		sfx++
	}
	if p == len(a) && p == len(b) {
		return "", 0, 0 // 完全相同（含两侧皆空）
	}
	pKeep := p - diffContext
	if pKeep < 0 {
		pKeep = 0
	}
	sKeep := sfx - diffContext
	if sKeep < 0 {
		sKeep = 0
	}
	am, bm := a[pKeep:len(a)-sKeep], b[pKeep:len(b)-sKeep]

	var out []string
	if len(am) > diffLCSWindow || len(bm) > diffLCSWindow {
		// 差异区超窗：整文件重写一类的场景。不做行对齐（那是拿审批延迟换精度），
		// 如实给出两侧头部——审阅者至少能看到「要变成什么样」。
		addedCount, removedCount := len(bm), len(am)
		out = append(out, fmt.Sprintf("@@ 差异区 %d → %d 行，超过 %d 行窗口，仅示头部",
			len(am), len(bm), diffLCSWindow))
		if len(am) > diffCoarseLines {
			am = am[:diffCoarseLines]
		}
		if len(bm) > diffCoarseLines {
			bm = bm[:diffCoarseLines]
		}
		for _, l := range am {
			out = append(out, "-"+l)
		}
		for _, l := range bm {
			out = append(out, "+"+l)
		}
		out = append(out, "…（diff 截断）")
		return strings.Join(out, "\n"), addedCount, removedCount
	}

	ops := diffOps(am, bm)
	totalAdded, totalRemoved := 0, 0
	for _, op := range ops {
		switch op.kind {
		case '+':
			totalAdded++
		case '-':
			totalRemoved++
		}
	}

	// 分组为 hunk：从每个改动点向后扩，相同行间隙 > 2×context 封组；
	// 组两端再向外扩 context 行（保留的上下文行通常已够，此扩是余量）。
	var groups [][2]int // [start,end) 于 ops 序列，含 context
	for i := 0; i < len(ops); {
		if ops[i].kind == ' ' {
			i++
			continue
		}
		end := i + 1
		for j := i; j < len(ops); j++ {
			if ops[j].kind != ' ' {
				end = j + 1
				continue
			}
			run := 0
			for k := j; k < len(ops) && ops[k].kind == ' '; k++ {
				run++
			}
			if run > 2*diffContext {
				break
			}
			end = j + run
		}
		gs := i - diffContext
		if gs < 0 {
			gs = 0
		}
		ge := end + diffContext
		if ge > len(ops) {
			ge = len(ops)
		}
		groups = append(groups, [2]int{gs, ge})
		i = ge
	}

	emitted := 0
	for _, g := range groups {
		var body []string
		aStart, bStart := 0, 0
		aCount, bCount := 0, 0
		for _, op := range ops[g[0]:g[1]] {
			switch op.kind {
			case ' ':
				if aCount == 0 && bCount == 0 {
					aStart, bStart = op.ai+1+pKeep, op.bi+1+pKeep
				}
				aCount++
				bCount++
			case '-':
				if aCount == 0 && bCount == 0 {
					aStart, bStart = op.ai+1+pKeep, op.bi+1+pKeep
				}
				aCount++
			case '+':
				if aCount == 0 && bCount == 0 {
					aStart, bStart = op.ai+1+pKeep, op.bi+1+pKeep
				}
				bCount++
			}
			body = append(body, string(op.kind)+op.text)
		}
		// ★ 纯增/纯删的 start 用 after-line 语义（unified 惯例）：旧侧零行时
		//   aStart = 插入点之前已有的行数（新文件 = 0 ⇒ `@@ -0,0 +1,N @@`）。
		if aCount == 0 {
			aStart = pKeep + ops[g[0]].ai
		}
		if bCount == 0 {
			bStart = pKeep + ops[g[0]].bi
		}
		head := fmt.Sprintf("@@ -%d,%d +%d,%d @@", aStart, aCount, bStart, bCount)
		for _, l := range append([]string{head}, body...) {
			if emitted >= diffMaxLines {
				out = append(out, fmt.Sprintf("…（diff 截断：超过 %d 行）", diffMaxLines))
				return strings.Join(out, "\n"), totalAdded, totalRemoved
			}
			out = append(out, l)
			emitted++
		}
	}
	return strings.Join(out, "\n"), totalAdded, totalRemoved
}

// splitLines：按 \n 切行，去掉末尾换行产生的空尾元素（"a\n" = 1 行，不是 2 行）。
func splitLines(s string) []string {
	if s == "" {
		return nil
	}
	lines := strings.Split(s, "\n")
	if lines[len(lines)-1] == "" {
		lines = lines[:len(lines)-1]
	}
	return lines
}

type diffOp struct {
	kind byte   // ' ' 相同 / '-' 旧删 / '+' 新增
	text string // 行内容（不含前缀字符）
	ai   int    // 旧文本行下标（0 起）
	bi   int    // 新文本行下标（0 起）
}

// diffOps：LCS 动态规划，产出对齐脚本。规模受 diffLCSWindow 约束
// （1500×1500 的 int32 表 ≈ 9MB，一次性、非热路径——可接受）。
func diffOps(a, b []string) []diffOp {
	n, m := len(a), len(b)
	dp := make([]int32, (n+1)*(m+1))
	w := m + 1
	for i := n - 1; i >= 0; i-- {
		for j := m - 1; j >= 0; j-- {
			var v int32
			if a[i] == b[j] {
				v = dp[(i+1)*w+(j+1)] + 1
			} else if dp[(i+1)*w+j] >= dp[i*w+j+1] {
				v = dp[(i+1)*w+j]
			} else {
				v = dp[i*w+j+1]
			}
			dp[i*w+j] = v
		}
	}

	ops := make([]diffOp, 0, n+m)
	i, j := 0, 0
	for i < n && j < m {
		switch {
		case a[i] == b[j]:
			ops = append(ops, diffOp{kind: ' ', text: a[i], ai: i, bi: j})
			i++
			j++
		case dp[(i+1)*w+j] >= dp[i*w+j+1]:
			ops = append(ops, diffOp{kind: '-', text: a[i], ai: i, bi: j})
			i++
		default:
			ops = append(ops, diffOp{kind: '+', text: b[j], ai: i, bi: j})
			j++
		}
	}
	for ; i < n; i++ {
		ops = append(ops, diffOp{kind: '-', text: a[i], ai: i, bi: j})
	}
	for ; j < m; j++ {
		ops = append(ops, diffOp{kind: '+', text: b[j], ai: i, bi: j})
	}
	return ops
}

// ── ask 的结构化提案（协议 v5 §3.6 可选 detail）─────────────────

// askDetail：为一次 ask 组装 detail。**问句文本（askPrompt）不动**——detail 是
// 叠加的审阅数据，问句仍是单行摘要与回落路径（GUI 拿不到/看不懂 detail 时显示它）。
//
// mcpRef 非 nil = MCP 工具调用（session.go 已查过 hub）。nil = 内置工具或查表
// 未命中。返回 nil = 不带该字段（未知工具「看不懂就不发」——比发一个残缺的诚实）。
func askDetail(name string, args map[string]any, root string, mcpRef *mcpToolRef) map[string]any {
	if mcpRef != nil {
		return mcpAskDetail(mcpRef.serverName, mcpRef.origName, args)
	}
	switch name {
	case "write_file":
		return writeFileDetail(args, root)
	case "edit_file":
		return editFileDetail(args)
	case "run_command":
		return runCommandDetail(args, root)
	case "web_fetch":
		return webFetchDetail(args)
	case "memory_save", "memory_delete":
		return memoryAskDetail(name, args, root)
	}
	// MCP 工具自 2026-11-06 起带 detail（判别值 "mcp"，见 mcpAskDetail）。走到
	// 这里 = 名字带 mcp__ 前缀却在 hub 里查不到——理论不可达（表里没有就轮不到
	// ask 门），防御式回落 nil，仍比发一张残缺卡诚实。
	return nil
}

// mcpAskDetail：MCP 工具调用的提案卡。★ 一版教训（2026-11-05，已撤销）：
// 曾把 `mcp__<srv>__<tool>` 复合名整个塞进 `detail.tool`——但那是 GUI 的**判别式**
// （协议 §3.6），复合名不枚举里 ⇒ 卡建出来、默认展开、里面一行垃圾。现在的
// 契约：判别值固定 "mcp"，服务名与真实工具名拆进 server / toolName（压缩名是
// 给模型的，给人看的必须是配置里的真名——hub.Lookup 的输出）。
//
// argsKv：参数的**显示友好**形态（键排序、值紧凑 JSON 文本化）——JSON 对象在
// wire 上无序，GUI 不该猜语义，core 自己把行准备好（与 run_command 的 note
// 「core 按换行分好行」同一分工）。原始参数全文在 tool_call 块的 args 卡里。
func mcpAskDetail(server, orig string, args map[string]any) map[string]any {
	keys := make([]string, 0, len(args))
	for k := range args {
		keys = append(keys, k)
	}
	sort.Strings(keys)
	kv := make([]map[string]string, 0, len(keys))
	for _, k := range keys {
		v := args[k]
		b, err := json.Marshal(v)
		if err != nil {
			// args 来自 JSON 解析，到不了这里；防御式降级成 %v 而不是丢弃该键。
			b = []byte(fmt.Sprintf("%v", v))
		}
		kv = append(kv, map[string]string{"k": k, "v": clipRunes(string(b), mcpArgClipRunes)})
	}
	return map[string]any{
		"tool":     "mcp",
		"server":   server,
		"toolName": orig,
		"argsKv":   kv,
	}
}

// mcpArgClipRunes：单个参数值在提案行里的上限（码点）。run_command 的命令
// 「不截断」是因为它是一条语义整体；MCP 参数是任意键值，一个值就能把 wire 行
// 撑爆（比如某工具的 content 参数），2048 码点足够看清"授权了什么"，全文在
// tool_call 块的 args 卡里。截断用现成的 clipRunes（agent.go，尾 …）。
const mcpArgClipRunes = 2048

// writeFileDetail：diff 的旧侧 = **批准前**的磁盘内容（不存在 = 新文件，标准
// `--- /dev/null` 头）。读不了（权限/目录/二进制）⇒ 不带 diff——审阅回落问句，
// 不编一个假 diff 出来。内容与现状完全一致 ⇒ diff 显示「无变化」而不是空卡。
func writeFileDetail(args map[string]any, root string) map[string]any {
	p, _ := args["path"].(string)
	content, hasContent := args["content"].(string)
	d := map[string]any{"tool": "write_file", "path": filepath.ToSlash(p)}
	if !hasContent {
		return d
	}
	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return d // 越界等会在执行时如实报错；这里不预演错误文本
	}
	body := ""
	if data, rerr := os.ReadFile(abs); rerr == nil && !hasNUL(data) {
		body = unifiedDiff(string(data), content)
	} else if rerr != nil && os.IsNotExist(rerr) {
		body = unifiedDiff("", content)
	}
	if body != "" {
		d["diff"] = fmt.Sprintf("--- a/%s\n+++ b/%s\n", filepath.ToSlash(p), filepath.ToSlash(p)) + body
	} else {
		d["diff"] = "（内容无变化）"
	}
	return d
}

// editFileDetail：替换**片段**的 diff（old_string→new_string，或 edits 多处拼接）——那正是本次
// 提议的改动本体；整文件上下文已在 tool_call 块的 args 里，不重复搬运。
func editFileDetail(args map[string]any) map[string]any {
	p, _ := args["path"].(string)
	d := map[string]any{"tool": "edit_file", "path": filepath.ToSlash(p)}
	if ops, isMulti, err := parseEditOps(args); err == nil && isMulti {
		d["editCount"] = len(ops)
		var chunks []string
		for i, op := range ops {
			body := unifiedDiff(op.oldStr, op.newStr)
			if body == "" {
				body = "（替换前后相同）"
			}
			if len(ops) > 1 {
				chunks = append(chunks, fmt.Sprintf("@@ edit %d/%d @@\n%s", i+1, len(ops), body))
			} else {
				chunks = append(chunks, body)
			}
		}
		d["diff"] = fmt.Sprintf("--- a/%s\n+++ b/%s\n", filepath.ToSlash(p), filepath.ToSlash(p)) + strings.Join(chunks, "\n")
		return d
	}
	if replaceAll, _ := args["replace_all"].(bool); replaceAll {
		d["replaceAll"] = true
	}
	oldStr, ok1 := args["old_string"].(string)
	newStr, ok2 := args["new_string"].(string)
	if ok1 && ok2 && oldStr != "" {
		if body := unifiedDiff(oldStr, newStr); body != "" {
			d["diff"] = fmt.Sprintf("--- a/%s\n+++ b/%s\n", filepath.ToSlash(p), filepath.ToSlash(p)) + body
		} else {
			d["diff"] = "（替换前后相同）"
		}
	}
	return d
}

// runCommandDetail：没有 diff，但**完整命令**（不截断——问句截 160 字符会让
// `&&` 后面那半看不见，恰恰是最危险的一半）与作用域三件必须摆出来。
func runCommandDetail(args map[string]any, root string) map[string]any {
	command, _ := args["command"].(string)
	timeout := runCmdTimeoutS
	if v, ok := args["timeout_seconds"].(float64); ok && v > 0 {
		timeout = int(v)
	}
	if timeout > runCmdMaxTimeS {
		timeout = runCmdMaxTimeS
	}
	if timeout < 1 {
		timeout = 1
	}
	d := map[string]any{
		"tool":           "run_command",
		"command":        command,
		"cwd":            detailCwd(args, root),
		"timeoutSeconds": timeout,
		"note":           getSandboxConfig().sandboxNote(timeout),
	}
	// v6：后台作业的 note 第二行换成作业预算（60 秒的 tool 超时对它不适用）。
	if bg, _ := args["background"].(bool); bg {
		d["background"] = true
		d["note"] = getSandboxConfig().sandboxBackgroundNote()
	}
	return d
}

// detailCwd：提案卡上的「目录」行 = **执行时真正会用**的那个目录。
// ★★ 2026-11-21 修的是一类谎：这里曾恒写 `filepath.ToSlash(root)`，而执行侧走
// `resolveCommandCwd` —— 模型传 `cwd: "sub"` 时命令真在 sub 里跑，卡片却告诉
// 用户「在根目录跑」。run_command 是全仓库语义最重的一张卡，它偏偏展示错了作用域
// （GUI 在 AppTranscript.cpp 把 `detail.cwd` 渲染成「目录」行）。
// ★ 解析失败时**不回落根目录**（那是第二种谎）：执行侧同样会拒绝这次调用，
// 所以卡上如实摆出模型写的那串，并标明它会被拒绝。
func detailCwd(args map[string]any, root string) string {
	raw, _ := args["cwd"].(string)
	raw = strings.TrimSpace(raw)
	if raw == "" {
		return filepath.ToSlash(root)
	}
	if abs, err := resolveCommandCwd(args, root); err == nil {
		return filepath.ToSlash(abs)
	}
	return filepath.ToSlash(raw) + "（无法解析：执行时会被拒绝）"
}

// delegationAskDetail：task 委派的 detail（agent.go prepareDelegation 调用）。
// 工具集**从 toolDefsFor(false, 1) 现取**，不手抄——「子代理看不见写/执行」的
// 实现就是那张表（tools.go depth>=1 分支）。两处各写一份迟早漂移：这一处曾写死
// 只读四件、而表里还带着三件写/执行，于是「授权文案」与「模型实际拿到的东西」
// 同时成立、互相打脸（2026-11-21 修）。
func delegationAskDetail(name, task string, o agentOpts) map[string]any {
	defs := toolDefsFor(false, 1)
	tools := make([]string, 0, len(defs))
	for _, d := range defs {
		tools = append(tools, d.Name)
	}
	return map[string]any{
		"tool":           "task",
		"task":           task,
		"name":           name,
		"tools":          tools,
		"maxTurns":       o.maxTurns,
		"timeoutSeconds": int(o.timeout.Seconds()),
	}
}

func webFetchDetail(args map[string]any) map[string]any {
	rawURL, _ := args["url"].(string)
	timeoutS := webFetchDefaultTimeoutS
	if v, has, ok := intArg(args, "timeout_seconds"); ok && has && v > 0 {
		timeoutS = v
		if timeoutS > webFetchMaxTimeoutS {
			timeoutS = webFetchMaxTimeoutS
		}
	}
	maxChars := webFetchDefaultMaxChars
	if v, has, ok := intArg(args, "max_chars"); ok && has {
		maxChars = v
		if maxChars < webFetchMinMaxChars {
			maxChars = webFetchMinMaxChars
		}
		if maxChars > webFetchMaxMaxChars {
			maxChars = webFetchMaxMaxChars
		}
	}
	rawMode, _ := args["raw"].(bool)
	note := fmt.Sprintf("仅允许公网 HTTP/HTTPS（已拦截内网与本机地址） · 上限 2MB / %d 字符", maxChars)
	if rawMode {
		note += " · raw 模式（不清洗 HTML）"
	}
	return map[string]any{
		"tool":           "web_fetch",
		"url":            strings.TrimSpace(rawURL),
		"timeoutSeconds": timeoutS,
		"note":           note,
	}
}

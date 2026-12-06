package main

// todo_test.go —— `todo_write` 的判据（2026-12-05）
//
// 分三层，缺一层都不算「判过」：
//  1. 纯函数：正负成对，且**断言拒绝理由**（防「改坏了但恰好还是 false」）；
//  2. 门：单变量 A/B —— 同一会话里只改「工具名」一个自变量，
//     `todo_write` 必须免 ask 而 `write_file` 必须仍 ask；
//  3. 裁表：`todo_write` 只在根代理出现 —— 这是「子代理无写权」那条纪律的
//     同族判据，靠运行时闸兜底的写法已被 2026-11-21 明确否决。

import (
	"fmt"
	"strings"
	"testing"
)

func todosArgs(items ...map[string]any) map[string]any {
	arr := make([]any, 0, len(items))
	for _, it := range items {
		arr = append(arr, it)
	}
	return map[string]any{"todos": arr}
}

func item(content, status string) map[string]any {
	return map[string]any{"content": content, "status": status}
}

// ── 1. 纯函数：正例 ────────────────────────────────────────────

func TestParseTodos_Valid(t *testing.T) {
	cases := []struct {
		name string
		args map[string]any
		want []todoItem
	}{
		{
			name: "三项态齐全",
			args: todosArgs(
				item("读现状锚点", todoCompleted),
				item("写白名单", todoInProgress),
				item("补探针", todoPending)),
			want: []todoItem{
				{"读现状锚点", todoCompleted},
				{"写白名单", todoInProgress},
				{"补探针", todoPending},
			},
		},
		{
			name: "单项",
			args: todosArgs(item("只有一条", todoPending)),
			want: []todoItem{{"只有一条", todoPending}},
		},
		{
			name: "空数组 = 清空（合法）",
			args: todosArgs(),
			want: []todoItem{},
		},
		{
			name: "content 前后空白被去掉",
			args: todosArgs(item("  两端留白  ", todoPending)),
			want: []todoItem{{"两端留白", todoPending}},
		},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			got, err := parseTodos(tc.args)
			if err != nil {
				t.Fatalf("不应报错：%v", err)
			}
			if len(got) != len(tc.want) {
				t.Fatalf("项数 = %d，want %d（%+v）", len(got), len(tc.want), got)
			}
			for i := range tc.want {
				if got[i] != tc.want[i] {
					t.Fatalf("第 %d 项 = %+v，want %+v", i, got[i], tc.want[i])
				}
			}
		})
	}
}

func TestParseTodos_Boundaries(t *testing.T) {
	// 恰好 50 项：必须接受（边界是「> 50」才拒，写错成 >= 会让 50 项任务没法用）。
	items := make([]map[string]any, 0, todoMaxItems)
	for i := 0; i < todoMaxItems; i++ {
		items = append(items, item("项", todoPending))
	}
	if _, err := parseTodos(todosArgs(items...)); err != nil {
		t.Fatalf("%d 项应被接受：%v", todoMaxItems, err)
	}
	// 超长 content：截断而不是拒绝（内容长不是模型的错，只是显示放不下）。
	long := strings.Repeat("字", todoContentMax+50)
	got, err := parseTodos(todosArgs(item(long, todoPending)))
	if err != nil {
		t.Fatalf("超长 content 不应报错：%v", err)
	}
	// ★ `clipRunes` 的语义是「保留 n 个码点 + 一个省略号」⇒ 结果恰为 n+1 码点。
	//   断言这个而不是「<= n+1」：截断点漂了（比如误用 n-1）也要红。
	if n := len([]rune(got[0].Content)); n != todoContentMax+1 {
		t.Fatalf("超长 content 应截到 %d 码点 + 省略号，got %d", todoContentMax, n)
	}
	if !strings.HasSuffix(got[0].Content, "…") {
		t.Fatalf("截断后应以省略号结尾，got %q", got[0].Content[len(got[0].Content)-3:])
	}
}

// ── 1. 纯函数：负例（每条都断言**为什么**被拒）──────────────────

func TestParseTodos_Invalid(t *testing.T) {
	tooMany := make([]map[string]any, 0, todoMaxItems+1)
	for i := 0; i <= todoMaxItems; i++ {
		tooMany = append(tooMany, item("项", todoPending))
	}
	cases := []struct {
		name string
		args map[string]any
		want string // 必须出现在错误里
	}{
		{"缺 todos 字段", map[string]any{}, "缺少 todos"},
		{"todos 为 null", map[string]any{"todos": nil}, "缺少 todos"},
		{"todos 是字符串", map[string]any{"todos": "读完再说"}, "必须是数组"},
		{"未知 status", todosArgs(item("x", "doing")), "status 非法"},
		{"status 缺失", todosArgs(map[string]any{"content": "x"}), "status 非法"},
		{"content 为空", todosArgs(item("   ", todoPending)), "缺少 content"},
		{"content 非字符串", todosArgs(map[string]any{"content": 42, "status": todoPending}), "缺少 content"},
		{"项不是对象", map[string]any{"todos": []any{"一项"}}, "必须是对象"},
		{"超过 50 项", todosArgs(tooMany...), "待办项过多"},
	}
	for _, tc := range cases {
		t.Run(tc.name, func(t *testing.T) {
			if _, err := parseTodos(tc.args); err == nil {
				t.Fatalf("应拒绝（期望理由含 %q），却通过了", tc.want)
			} else if !strings.Contains(err.Error(), tc.want) {
				t.Fatalf("拒绝理由 = %q，应含 %q", err.Error(), tc.want)
			}
		})
	}
}

// ── 1c. 摘要素：模型靠它判断自己漏没漏标状态 ─────────────────────

func TestTodoSummary(t *testing.T) {
	if got := todoSummary(nil); !strings.Contains(got, "已清空") {
		t.Fatalf("空清单摘要 = %q，应说明已清空", got)
	}
	items := []todoItem{
		{"a", todoCompleted}, {"b", todoCompleted},
		{"c", todoInProgress},
		{"d", todoPending}, {"e", todoPending},
	}
	got := todoSummary(items)
	for _, want := range []string{"5 项", "2 完成", "1 进行中", "2 待办"} {
		if !strings.Contains(got, want) {
			t.Fatalf("摘要 = %q，缺少 %q", got, want)
		}
	}
}

// ── 1d. 失败时 tool_result 必须 ok=false 且带原因（GUI 靠它决定「不合并」）

func TestToolTodoWrite_FailClosed(t *testing.T) {
	res := toolTodoWrite(map[string]any{"todos": []any{item("x", "yolo")}})
	if res.OK {
		t.Fatal("非法 status 必须 ok=false")
	}
	if !strings.Contains(res.Output, "未更新") {
		t.Fatalf("失败输出应明确说「未更新」，got %q", res.Output)
	}
	ok := toolTodoWrite(todosArgs(item("正经活", todoPending)))
	if !ok.OK || !strings.Contains(ok.Output, "已更新") {
		t.Fatalf("合法清单应成功，got ok=%v output=%q", ok.OK, ok.Output)
	}
}

// ── 2. 门：单变量 A/B ────────────────────────────────────────────
//
// 两臂只改 `c.Name` 一个自变量；`--allow-tools=`（空值 = 全 ask）会给出空
// allowTools 表，这正是最严的配置。判据是「todo_write 免门 ∧ write_file 不豁免」：
// 只测前者会漏掉「把整张门拆了」这种错，只测后者则测不到本次改动。

func TestSkipAskReason_TodoWriteIsDisplayOnly(t *testing.T) {
	s, _, _, _ := newTestSession(t, "http://127.0.0.1:0", "", "")
	// `--allow-tools=`：全 ask。
	s.allowTools = map[string]bool{}
	s.permissionMode = permissionAsk
	s.autoReadOnlyCmds = false

	todo := aggregatedCall{ID: "c1", Name: "todo_write",
		Arguments: `{"todos":[{"content":"x","status":"pending"}]}`}
	if skip, why := s.skipAskReason(todo, parseArgs(todo.Arguments)); !skip {
		t.Fatalf("todo_write 应免 ask（%v）", why)
	}

	// 同臂对照：写工具在 ask 档必须仍过门。
	wr := aggregatedCall{ID: "c2", Name: "write_file",
		Arguments: `{"path":"a.txt","content":"x"}`}
	if skip, _ := s.skipAskReason(wr, parseArgs(wr.Arguments)); skip {
		t.Fatal("write_file 在 permission=ask 且无 --allow-tools 时不得免 ask")
	}

	// 第二臂：edit 档也不该把 todo_write 的免门建立在「写工具放行」上
	// （即上面那条先于 edit 分支生效，顺序改了也仍然成立）。
	s.permissionMode = permissionEdit
	if skip, _ := s.skipAskReason(todo, parseArgs(todo.Arguments)); !skip {
		t.Fatal("permission=edit 时 todo_write 仍应免 ask")
	}
}

// ── 3. 裁表：只有根代理拿得到 ────────────────────────────────────

func hasTodo(defs []toolDef) bool {
	for _, d := range defs {
		if d.Name == "todo_write" {
			return true
		}
	}
	return false
}

func TestToolDefsFor_TodoWriteRootOnly(t *testing.T) {
	if !hasTodo(toolDefsFor(true, 0)) {
		t.Fatal("根代理（agents 开）必须拿到 todo_write")
	}
	if !hasTodo(toolDefsFor(false, 0)) {
		t.Fatal("根代理（agents 关）也必须拿到 todo_write——与子代理无关")
	}
	if hasTodo(toolDefsFor(true, 1)) {
		t.Fatal("子代理不得拿到 todo_write：它的任务是一次只读探查，不该立第二份清单")
	}
}

func TestMaskHistory_PreservesLatestTodoWrite(t *testing.T) {
	bigTodoArgs := fmt.Sprintf(`{"todos":[{"content":%q,"status":"in_progress"}]}`, strings.Repeat("步骤详情", 300))
	oldTodoArgs := fmt.Sprintf(`{"todos":[{"content":%q,"status":"pending"}]}`, strings.Repeat("旧步骤", 300))
	bigOther := strings.Repeat("输出内容", 400)

	history := []chatMessage{
		{Role: "user", Content: "开始"},
		{Role: "assistant", ToolCalls: []apiToolCall{{ID: "t_old", Type: "function", Function: funcSpec{Name: "todo_write", Arguments: oldTodoArgs}}}},
		{Role: "tool", ToolCallID: "t_old", Content: "ok"},
		{Role: "assistant", ToolCalls: []apiToolCall{{ID: "t_last", Type: "function", Function: funcSpec{Name: "todo_write", Arguments: bigTodoArgs}}}},
		{Role: "tool", ToolCallID: "t_last", Content: "ok"},
		{Role: "assistant", ToolCalls: []apiToolCall{{ID: "r1", Type: "function", Function: funcSpec{Name: "read_file", Arguments: `{"path":"a"}`}}}},
		{Role: "tool", ToolCallID: "r1", Content: bigOther},
		{Role: "assistant", ToolCalls: []apiToolCall{{ID: "r2", Type: "function", Function: funcSpec{Name: "read_file", Arguments: `{"path":"b"}`}}}},
		{Role: "tool", ToolCallID: "r2", Content: bigOther},
	}

	masked, _ := maskHistory(history, 1)
	if masked[1].ToolCalls[0].Function.Arguments == oldTodoArgs {
		t.Fatalf("更早的 todo_write 参数应允许被折叠")
	}
	if masked[3].ToolCalls[0].Function.Arguments != bigTodoArgs {
		t.Fatalf("最后一条 todo_write 的参数必须保留原文，got %q", masked[3].ToolCalls[0].Function.Arguments)
	}
}

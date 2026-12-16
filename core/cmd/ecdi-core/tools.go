// tools.go —— 十件：只读四件（P3 规格 §4.4 / D2）+ 写入/执行三件（2026-11-04）
// + 后台作业控制面三件（协议 v6，2026-11-05）。
//
//	只读：read_file / list_dir / find_files / grep
//	改变世界：write_file / edit_file / run_command
//	作业控制：job_output / job_kill / job_list（只给根代理）
//
// ★ 十件里只有**只读四件**发给子代理（toolDefsFor depth>=1）——委派卡与子代理
// system prompt 都按这四件授权，表必须同源。
//
// 安全边界（规格 §4.3/§5）：只读 ≠ 无害（read_file 读得到一切可读文件），
// 写入/执行更是**直接动手**。三道闸：
//   ① **工作区边界**：解析后的路径必须在 workspace 内（绝对路径出了根 = 拒绝；
//      `..` 段在 Clean 后逃出根 = 拒绝；符号链接/junction 按**真实路径**再判一次）；
//   ② **ask 门**（session.go 负责，本文件不管）：只读四件是 `--allow-tools` 的
//      **默认豁免值**；write_file / edit_file / run_command **不在默认值里**，
//      ⇒ 逐次过门。把写/执行塞进默认值等于把 ask 门废掉，不要做；
//   ③ **子进程环境**：`run_command` 继承进程环境，但 **剔除密钥**
//      （ECDI_CORE_KEY / ECDI_PROVIDER_*_KEY）——密钥走启动环境层是本项目的
//      既定决定（P3 规格 D5），一条 `env`/`set` 就能把它印到模型眼前，
//      那等于绕开这条决定。
//
// 所有上限（40KB / 500 项 / 200 命中 / 2MB 写入 / 24KB 输出）截断时**显式标注**
// ——静默截断会让模型拿着半份结果下结论，比报错更糟。

package main

import (
	"bufio"
	"bytes"
	"context"
	"fmt"
	"io"
	"io/fs"
	"os"
	"path"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"time"
)

const (
	readFileLimit  = 40 * 1024 // 单文件读取上限（超出截断并标注）
	listDirLimit   = 500       // 单层目录项上限
	findFilesLimit = 500       // find_files 命中文件上限
	grepHitLimit   = 200       // grep 命中行上限
	grepSkipBytes  = 1 << 20   // >1MB 的文件跳过
	binaryProbeLen = 8 * 1024  // 二进制探测窗口（前 8KB 见 NUL 即判二进制）

	// ── 写入/执行三件（2026-11-04）──
	writeFileLimit = 2 << 20  // 单次写入上限 2MB（再大就不是"改代码"了，是搬数据）
	editFileLimit  = 1 << 20  // 可编辑文件上限 1MB（readFileLimit 的 40KB 对编辑太窄）
	runCmdOutLimit = 24 << 10 // 命令输出上限；超出保留**头尾各半**（错误多在尾部）
	runCmdTimeoutS = 60       // 命令默认超时（秒）
	runCmdMaxTimeS = 300      // 命令超时上限（秒）——再长该用后台任务，不是卡住一轮对话
)

// toolResult = 一次工具执行的产物（GUI 渲染与模型输入用**同一份**文本，
// P3 规格 §4.4——两份文本会出现「GUI 看到的和模型拿到的不一样」）。
type toolResult struct {
	OK     bool
	Output string
	Images []chatImage
}

// executeTool：分发 + 执行。root = 当前工作区（绝对、`/` 分隔，§3.9 规范形）。
// 无作业表的调用方（测试 / 子代理）走这里：run_command 的 background=true 会被拒绝。
func executeTool(name string, args map[string]any, root string) toolResult {
	return executeToolWithJobs(name, args, root, nil, "")
}

// executeToolWithJobs：带后台作业表的分发（协议 v6）。
// callID = 发起这次调用的 tool_call 块 id，job 的 start 事件要挂到它下面（I14）。
func executeToolWithJobs(name string, args map[string]any, root string, jobs *jobHub, callID string) toolResult {
	return executeToolWithContext(context.Background(), name, args, root, jobs, callID)
}

func executeToolWithContext(ctx context.Context, name string, args map[string]any, root string, jobs *jobHub, callID string) toolResult {
	return executeToolWithRuntime(ctx, name, args, root, jobs, nil, callID)
}

func executeToolWithRuntime(ctx context.Context, name string, args map[string]any, root string, jobs *jobHub, timers *timerHub, callID string) toolResult {
	switch name {
	case "read_file":
		return toolReadFile(args, root)
	case "read_image":
		return toolReadImage(args, root)
	case "list_dir":
		return toolListDir(args, root)
	case "find_files":
		return toolFindFiles(args, root)
	case "grep":
		return toolGrep(args, root)
	case "write_file":
		return toolWriteFile(args, root)
	case "edit_file":
		return toolEditFile(args, root)
	case "run_command":
		if bg, _ := args["background"].(bool); bg {
			if jobs == nil {
				return toolResult{OK: false, Output: "后台任务只在主代理可用（子代理没有作业表）"}
			}
			return jobs.toolStart(args, root, callID, getSandboxConfig())
		}
		return toolRunCommand(args, root)
	case "job_output":
		if jobs == nil {
			return toolResult{OK: false, Output: "后台任务只在主代理可用"}
		}
		return jobs.toolOutput(args)
	case "job_kill":
		if jobs == nil {
			return toolResult{OK: false, Output: "后台任务只在主代理可用"}
		}
		return jobs.toolKill(args)
	case "job_list":
		if jobs == nil {
			return toolResult{OK: false, Output: "后台任务只在主代理可用"}
		}
		return jobs.toolList()
	case "schedule_timer":
		if timers == nil {
			return toolResult{OK: false, Output: "定时器只在主代理可用"}
		}
		return timers.toolSchedule(args, callID)
	case "timer_list":
		if timers == nil {
			return toolResult{OK: false, Output: "定时器只在主代理可用"}
		}
		return timers.toolList()
	case "timer_cancel":
		if timers == nil {
			return toolResult{OK: false, Output: "定时器只在主代理可用"}
		}
		return timers.toolCancel(args)
	case "todo_write":
		// ★ 待办清单（2026-12-05）：零副作用，见 todo.go 文件头三条规矩。
		//   子代理拿不到这件工具（toolDefsFor 只给根代理），走到这里说明
		//   有人绕过裁表，仍按正常校验回答——它不改任何东西，故无需闸。
		return toolTodoWrite(args)
	case "web_fetch":
		return toolWebFetch(ctx, args)
	case "memory_search", "memory_read", "memory_save", "memory_delete":
		return executeMemoryTool(name, args, root)
	}
	return toolResult{OK: false, Output: fmt.Sprintf(
		"未知工具 %q（可用：read_file / read_image / list_dir / find_files / grep / write_file / edit_file / run_command / job_output / job_kill / job_list / schedule_timer / timer_list / timer_cancel / todo_write / web_fetch）", name)}
}

// toolDefsFor：上交 API 的工具定义（JSON Schema）。
//
// ★ 2026-11-04（协议 v5）：按**代理身份**裁表，两个维度各自独立：
//   - agents=false（`--agents` 关闭）⇒ 根代理也没有 `task`，上交的数组
//     与今天逐字节一致（本项目「既有路径逐位不变」的纪律，回归基线靠它）；
//   - depth>=1（子代理）⇒ 只有**只读四件**：没有 `task`，也没有 `write_file` /
//     `edit_file` / `run_command` / `job_*`。深度固定为 1、写权为零，都不是靠
//     运行时拒绝，而是**它根本没拿到这些工具**：模型看不见就不可能调用，
//     运行时那道 guard 只是给「未来谁改了这张表」准备的兜底。
func toolDefsFor(agents bool, depth int) []toolDef {
	str := func(desc string) map[string]any {
		return map[string]any{"type": "string", "description": desc}
	}
	obj := func(props map[string]any, required ...string) map[string]any {
		// ★ 零实参的可变参数是 **nil slice** ⇒ json.Marshal 出 `"required":null`，
		//   DeepSeek 严格 schema 校验直接 400（"null is not of type array"）。
		//   必须归一成空数组。
		if required == nil {
			required = []string{}
		}
		return map[string]any{"type": "object", "properties": props, "required": required}
	}
	pathProp := func() map[string]any { return str("工作区内相对路径（或工作区内绝对路径）") }
	// ── 只读五件：**所有代理**都有（子代理的全部工具面就是这五件）──
	defs := []toolDef{
		{Name: "read_file", Description: "读取工作区内的一个文本文件（UTF-8，单次上限 40KB，超出截断并标注；可用 start_line / end_line 按行分段读取）",
			Parameters: obj(map[string]any{
				"path":       pathProp(),
				"start_line": map[string]any{"type": "integer", "description": "起始行号（从 1 开始，可选）"},
				"end_line":   map[string]any{"type": "integer", "description": "结束行号（含该行，从 1 开始，可选）"},
			}, "path")},
		{Name: "read_image", Description: "读取工作区内的图片文件供视觉理解（支持 PNG / JPEG / GIF / WebP，单文件上限 20MB；超大图片会自动等比缩放压缩）。读取代码或文本/SVG 请用 read_file",
			Parameters: obj(map[string]any{
				"path":          pathProp(),
				"max_dimension": map[string]any{"type": "integer", "description": "可选，长边最大像素（默认 1568，范围 256–2048）"},
				"detail":        str("可选，视觉细节档位：auto（默认）/ low / high"),
			}, "path")},
		{Name: "list_dir", Description: "列出工作区内某目录的单层内容（目录在前带 / 尾，文件在后，按名排序）",
			Parameters: obj(map[string]any{"path": pathProp()})},
		{Name: "find_files", Description: "在工作区内按文件名或路径 glob 模式递归查找文件（跳过 .git，上限 500 条）",
			Parameters: obj(map[string]any{
				"path":    pathProp(),
				"pattern": str("可选 glob 模式：不含 / 时按文件名匹配（如 *.cpp、Probe*.cpp），含 / 时按相对路径匹配（支持 **，如 gui/**/*.h）；省略则列出全部文件"),
			})},
		{Name: "grep", Description: "在工作区内递归搜索正则（跳过二进制与 >1MB 文件，上限 200 条命中；可用 glob 过滤文件名/路径）",
			Parameters: obj(map[string]any{
				"path":    pathProp(),
				"pattern": str("Go 正则表达式（RE2 语法）"),
				"glob":    str("可选文件过滤模式（如 *.cpp、*.go、gui/**/*.h），只搜索匹配的文件"),
			}, "pattern")},
	}
	// ── 写入/执行三件 + 后台作业三件：**只给根代理** ──
	//
	// ★ 2026-11-21：子代理**不拿**写/执行三件。委派卡（diff.go delegationAskDetail）、
	//   子代理 system prompt（agent.go messages）、运行时闸（agent.go isReadOnlyTool）
	//   三处都按「只读四件」授权 —— 而表曾把这三件照发给子代理，等于让模型按自己的
	//   schema 动手、白烧一轮预算，再在转录里留一条错误行。本文件头立的纪律是
	//   「它根本没拿到这个工具，模型看不见就不可能调用，运行时闸只是兜底」，
	//   三件写/执行恰恰没走这条路；一旦有人放松那道闸，委派就静默变成写权限。
	//
	//   根代理每次调用都会先过 ask 门，除非运行者用 --allow-tools 显式豁免。
	if depth == 0 {
		defs = append(defs, memoryToolDefs()...)
		defs = append(defs,
			toolDef{Name: "write_file",
				Description: "整文件写入工作区内的文本文件（新建或覆盖；会自动建父目录；上限 2MB）。会改变磁盘内容，执行前需用户确认",
				Parameters: obj(map[string]any{
					"path":    pathProp(),
					"content": str("完整文件内容（UTF-8）。写空文件必须显式传 \"\"，缺参数 ≠ 空内容"),
				}, "path", "content")},
			toolDef{Name: "edit_file",
				Description: "在工作区内按**逐字节精确匹配**替换文本（单处传 old_string+new_string，同文件多处传 edits 数组按序原子应用；默认要求唯一匹配，replace_all=true 允许替换全部；文件上限 1MB）。改小段内容优先用它，别整文件重写",
				Parameters: obj(map[string]any{
					"path":        pathProp(),
					"old_string":  str("单处编辑：要被替换的原文，必须与文件内容逐字节一致（含缩进与换行）"),
					"new_string":  str("单处编辑：替换后的文本；传 \"\" 表示删除该片段"),
					"replace_all": map[string]any{"type": "boolean", "description": "单处编辑：为 true 时替换全部匹配（默认 false = 要求唯一）"},
					"edits": map[string]any{
						"type":        "array",
						"description": "同文件多处编辑（与 old_string/new_string 二选一）：按顺序原子应用，任一项失败则整文件不写入",
						"items": obj(map[string]any{
							"old_string":  str("要被替换的原文"),
							"new_string":  str("替换后的文本；传 \"\" 表示删除"),
							"replace_all": map[string]any{"type": "boolean", "description": "为 true 时替换全部匹配（默认 false）"},
						}, "old_string", "new_string"),
					},
				}, "path")},
			toolDef{Name: "run_command",
				Description: "在工作区目录（默认根目录，可用 cwd 指定工作区内子目录）下执行一条 shell 命令，返回合并后的 stdout+stderr。会改变世界，执行前需用户确认",
				Parameters: obj(map[string]any{
					"command":         str(shellPromptHint()),
					"cwd":             str("可选工作目录（工作区内相对路径或绝对路径，默认工作区根目录）"),
					"timeout_seconds": map[string]any{"type": "number", "description": "超时秒数，默认 60，上限 300"},
					"background":      map[string]any{"type": "boolean", "description": "为 true 时后台运行、立即返回 job_id（长构建/测试/dev server 用）；用 job_output 取输出、job_kill 终止"},
				}, "command")},
			// ── 后台任务（协议 v6）：同样只给根代理 ──
			toolDef{Name: "job_output",
				Description: "取后台任务的增量输出（每个作业一个读游标）。作业没结束时可以等 wait_seconds 秒再看",
				Parameters: obj(map[string]any{
					"job_id":       str("run_command(background=true) 返回的 job_id，如 j1"),
					"wait_seconds": map[string]any{"type": "number", "description": "可选，等新输出的秒数（0–30，默认 0）"},
				}, "job_id")},
			toolDef{Name: "job_kill",
				Description: "终止一个后台任务（整树清退），返回尾部输出与退出码",
				Parameters:  obj(map[string]any{"job_id": str("要终止的 job_id")}, "job_id")},
			toolDef{Name: "job_list",
				Description: "列出本会话的后台任务（id / 状态 / 时长 / 输出量 / 命令首行）",
				Parameters:  obj(map[string]any{})},
			toolDef{Name: "schedule_timer",
				Description: "创建一个一次性会话定时器：到期后自动注入 prompt 唤醒当前会话继续执行（会话关闭/冻结时失效）",
				Parameters: obj(map[string]any{
					"delay_seconds": map[string]any{"type": "integer", "description": "多少秒后触发（1..86400）"},
					"prompt":        str("到期后自动注入给自己的指令内容"),
					"label":         str("可选，简短显示标签（默认取 prompt 首行）"),
				}, "delay_seconds", "prompt")},
			toolDef{Name: "timer_list",
				Description: "列出本会话的定时器（id / 状态 / 剩余时间 / 标签）",
				Parameters:  obj(map[string]any{})},
			toolDef{Name: "timer_cancel",
				Description: "取消一个尚未触发的定时器",
				Parameters:  obj(map[string]any{"timer_id": str("要取消的 timer_id，如 t1")}, "timer_id")},
			// ── 待办清单（2026-12-05，协议零改动）──
			// ★ 只给根代理：子代理的任务是「一次只读探查」，它自己那点步骤不值得
			//   再立一份清单；给了反而会让委派卡上出现第二份互不相干的进度。
			toolDef{Name: "todo_write",
				Description: "可选工具：处理复杂多步任务时可按需调用它向用户同步待办清单（整表覆盖）；" +
					"每推进进度可重发更新各项 status。简单任务、单步任务或无需跟踪时不必调用。" +
					"它只影响界面显示，不改磁盘、不执行命令。",
				Parameters: obj(map[string]any{
					"todos": map[string]any{
						"type": "array",
						"description": "完整清单（每次整表覆盖，不是增量）。最多 50 项；传 [] 表示清空。" +
							"同一时刻最多一项 in_progress。",
						"items": obj(map[string]any{
							"content": str("这项要做什么（一句话，写成动作）"),
							"status":  str("pending（未开始）/ in_progress（正在做）/ completed（已完成）"),
						}, "content", "status"),
					},
				}, "todos")},
			toolDef{Name: "ask_user",
				Description: "向用户弹出结构化澄清卡片（2–6 个选项，支持单选/多选与自定义补充）并等待用户选择。" +
					"仅在需求存在真实歧义或有多个合理设计方向需要用户拍板时调用（尤其是 plan 模式）；" +
					"明确需求或简单问题不要滥用。",
				Parameters: obj(map[string]any{
					"question": str("要向用户澄清的问题（简洁明了）"),
					"options": map[string]any{
						"type":        "array",
						"description": "2–6 个供用户选择的选项",
						"items": obj(map[string]any{
							"label":       str("选项标题"),
							"description": str("可选，简短补充说明"),
						}, "label"),
					},
					"multi_select": map[string]any{"type": "boolean", "description": "是否允许多选（默认 false）"},
					"allow_custom": map[string]any{"type": "boolean", "description": "是否允许用户输入自定义回答（默认 true）"},
				}, "question", "options")},
			toolDef{Name: "web_fetch",
				Description: "抓取指定公网 HTTP/HTTPS 网页或文本接口内容（自动清洗 HTML 为可读文本，带 SSRF 防护、2MB 下载上限与字符截断）。每次调用需用户确认",
				Parameters: obj(map[string]any{
					"url":             str("要抓取的公网 HTTP/HTTPS URL"),
					"max_chars":       map[string]any{"type": "integer", "description": "返回正文最大字符数（默认 20000，范围 500–40000）"},
					"timeout_seconds": map[string]any{"type": "integer", "description": "请求超时秒数（默认 15，上限 30）"},
					"raw":             map[string]any{"type": "boolean", "description": "为 true 时保留原始 HTML/文本不做清洗（默认 false）"},
				}, "url")},
		)
	}
	// ── 子代理（协议 v5）：只给根代理，且只在 --agents 开启时 ──
	if agents && depth == 0 {
		defs = append(defs, toolDef{
			Name: "task",
			Description: "把一个**只读**探查任务派给子代理：它有自己的独立上下文，做完只回一段结论。" +
				"同一条回复里给多个 task 会并行执行。适合互不依赖的调查（找入口、查定义、比对两处实现）；" +
				"写文件/跑命令不要派——子代理只能读，你自己做。",
			Parameters: obj(map[string]any{
				"task": str("交给子代理的完整任务描述（它看不到我们的对话，必须自足：要查什么、在哪、判断标准）"),
				"name": str("可选，显示名（代理卡片标题）；缺省取任务首句"),
			}, "task"),
		})
	}
	return defs
}

// ── 路径边界 ────────────────────────────────────────────────────

// resolveInWorkspace：把用户给的 path 解析成 workspace 内的绝对路径。
//
// ★ 边界是**解析后**判的，不是字符串前缀判的：`notes/../../etc/passwd` 在
// Clean 后逃出根，必须拒绝——这正是「相对路径以 workspace 为根」的全部意义。
// Windows 上 root 与 p 的大小写差异用 strings.EqualFold 处理（卷符无关语义）。
func resolveInWorkspace(root, p string) (string, error) {
	if strings.TrimSpace(p) == "" {
		p = "."
	}
	var abs string
	if filepath.IsAbs(p) {
		abs = filepath.Clean(p)
	} else {
		abs = filepath.Clean(filepath.Join(root, p))
	}
	rootClean := filepath.Clean(root)
	if !withinRoot(rootClean, abs) {
		return "", fmt.Errorf("路径越界：%s 不在工作区内（%s）", p, rootClean)
	}
	// ★★ 2026-11-02：符号链接 / junction 逃逸。
	//   上面的判断是**字符串**归一（Clean），不解析链接——工作区内一个指向外面的
	//   symlink/junction 会以「看起来在根内」的形态通过，然后真读到工作区外。
	//   只读四件默认免 ask（main.go 的 --allow-tools 默认值）之后，这条从"理论"
	//   变成"实际"：中间没有人再拦一下了，闸必须在这里。
	//   ★ root 自身可能就是链接（junction 到别的盘），所以两边都解析后再比。
	//   ★ 为什么不用 filepath.EvalSymlinks：实测（2026-11-02，本机）它对 **junction**
	//     报 "The system cannot find the path specified"（`os.Readlink` 却是有效的），
	//     于是"解析失败 ⇒ 按原样放行"会让 junction 逃逸**整条漏过去**——第一版就是这么
	//     漏的，`TestResolveInWorkspace_SymlinkEscape` 当场把它抓出来。故改用逐段
	//     `os.Readlink` 自己走（对 symlink 与 junction 都有效）。
	//   ★ 返回**原始** abs 而不是解析后的真实路径：调用方拿到的路径与模型/用户写的
	//     一致（错误信息、`path` 回显都还在工作区语义里）；边界已判过。
	if real := realPathWithin(abs); real != "" {
		if !withinRoot(realPathWithin(rootClean), real) {
			return "", fmt.Errorf("路径越界：%s 经符号链接指向工作区外（%s）", p, real)
		}
	}
	return abs, nil
}

// realPathWithin：沿路径**逐段**解析重解析点（symlink / junction），返回真实路径。
//   - 每遇到一个能 `os.Readlink` 的段，就把它的目标拼上剩余段**重新从头走**——
//     链接目标本身还可能是链接（`budget` 是防环上界，用完就返回当前结果）。
//   - 解析不动（段不存在 / 无权限 / 不是链接）⇒ 原样返回已走过的部分。这是
//     **不猜**：宁可让后续 `os.Stat` 报"不可访问"，也不在这里凭空换一条路径。
func realPathWithin(p string) string { return realPathDepth(p, 32) }

func realPathDepth(p string, budget int) string {
	vol := filepath.VolumeName(p)
	sep := string(filepath.Separator)
	cur := filepath.Clean(vol + sep)
	parts := strings.Split(strings.TrimPrefix(filepath.Clean(p), vol+sep), sep)
	for i, part := range parts {
		if part == "" || part == "." {
			continue
		}
		cur = filepath.Join(cur, part)
		tgt, err := os.Readlink(cur)
		if err != nil {
			continue // 不是链接（或读不了）——按字面路径继续
		}
		if !filepath.IsAbs(tgt) {
			tgt = filepath.Join(filepath.Dir(cur), tgt)
		}
		rest := filepath.Join(append([]string{tgt}, parts[i+1:]...)...)
		if budget <= 0 {
			return filepath.Clean(rest) // 防环：跳数用尽，如实返回当前猜测（后续 Stat 兜）
		}
		return realPathDepth(rest, budget-1)
	}
	return cur
}

func withinRoot(root, abs string) bool {
	if samePath(root, abs) {
		return true
	}
	rel, err := filepath.Rel(root, abs)
	if err != nil {
		return false
	}
	// Rel 成功但结果以 .. 开头 = 在根之外（含兄弟目录）
	return rel != ".." && !strings.HasPrefix(rel, ".."+string(filepath.Separator))
}

func samePath(a, b string) bool {
	return strings.EqualFold(filepath.Clean(a), filepath.Clean(b))
}

// ── 三件 ────────────────────────────────────────────────────────

func intArg(args map[string]any, key string) (int, bool, bool) {
	v, exists := args[key]
	if !exists || v == nil {
		return 0, false, true
	}
	switch n := v.(type) {
	case float64:
		return int(n), true, true
	case int:
		return n, true, true
	case int64:
		return int(n), true, true
	default:
		return 0, true, false
	}
}

func toolReadFile(args map[string]any, root string) toolResult {
	p, _ := args["path"].(string)
	if strings.TrimSpace(p) == "" {
		return toolResult{OK: false, Output: "read_file 缺少 path 参数"}
	}
	startLine, hasStart, okStart := intArg(args, "start_line")
	endLine, hasEnd, okEnd := intArg(args, "end_line")
	if !okStart || !okEnd {
		return toolResult{OK: false, Output: "start_line / end_line 必须是整数"}
	}
	if (hasStart && startLine < 1) || (hasEnd && endLine < 1) {
		return toolResult{OK: false, Output: "start_line / end_line 必须 >= 1"}
	}
	if hasStart && hasEnd && startLine > endLine {
		return toolResult{OK: false, Output: fmt.Sprintf("start_line (%d) 不能大于 end_line (%d)", startLine, endLine)}
	}

	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}
	st, err := os.Stat(abs)
	if err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("文件不可访问：%v", err)}
	}
	if st.IsDir() {
		return toolResult{OK: false, Output: "path 是目录，read_file 只读文件（列目录用 list_dir）"}
	}
	f, err := os.Open(abs)
	if err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("打开失败：%v", err)}
	}
	defer f.Close()

	if !hasStart && !hasEnd {
		buf := make([]byte, readFileLimit+1)
		n, _ := f.Read(buf)
		data := buf[:n]
		if hasNUL(data) {
			if imgMIME := detectImageMIME(data); imgMIME != "" {
				return toolResult{OK: false, Output: fmt.Sprintf("检测到图片文件（%s），read_file 只处理文本，请改用 read_image 工具读取", imgMIME)}
			}
			return toolResult{OK: false, Output: "疑似二进制文件（含 NUL 字节），read_file 只处理文本"}
		}
		text := string(data)
		if n > readFileLimit {
			// ★ 同 grep：截断点退到字符边界，否则中文/emoji 文件会以半个字符收尾。
			text = safeCut(text, readFileLimit) +
				fmt.Sprintf("\n（截断：文件共 %d 字节，只读前 %d 字节）", st.Size(), readFileLimit)
		}
		if text == "" {
			return toolResult{OK: true, Output: "（空文件，0 字节）"}
		}
		return toolResult{OK: true, Output: text}
	}

	if !hasStart {
		startLine = 1
	}
	reader := bufio.NewReaderSize(f, 64*1024)
	var out strings.Builder
	lineNo := 0
	lastIncluded := 0
	for {
		line, err := reader.ReadString('\n')
		if len(line) > 0 {
			if hasNUL([]byte(line)) {
				if lineNo == 0 {
					if imgMIME := detectImageMIME([]byte(line)); imgMIME != "" {
						return toolResult{OK: false, Output: fmt.Sprintf("检测到图片文件（%s），read_file 只处理文本，请改用 read_image 工具读取", imgMIME)}
					}
				}
				return toolResult{OK: false, Output: "疑似二进制文件（含 NUL 字节），read_file 只处理文本"}
			}
			lineNo++
			if lineNo >= startLine && (!hasEnd || lineNo <= endLine) {
				if out.Len()+len(line) > readFileLimit {
					rem := readFileLimit - out.Len()
					if rem > 0 {
						out.WriteString(safeCut(line, rem))
					}
					out.WriteString(fmt.Sprintf("\n（截断：第 %d 行起已达单次 %d 字节上限，请缩小 start_line/end_line 分段读取）",
						startLine, readFileLimit))
					return toolResult{OK: true, Output: out.String()}
				}
				out.WriteString(line)
				lastIncluded = lineNo
			}
			if hasEnd && lineNo >= endLine {
				break
			}
		}
		if err != nil {
			if err == io.EOF {
				break
			}
			return toolResult{OK: false, Output: fmt.Sprintf("读取失败：%v", err)}
		}
	}
	if lineNo == 0 {
		// 空文件：老代码在这里回一个空串，模型分不清「文件是空的」与「工具坏了」。
		return toolResult{OK: true, Output: "（空文件，0 字节；没有可读的行）"}
	}
	if lastIncluded == 0 && lineNo > 0 && startLine > lineNo {
		return toolResult{OK: true, Output: fmt.Sprintf("（文件共 %d 行，start_line=%d 超出范围）", lineNo, startLine)}
	}
	return toolResult{OK: true, Output: out.String()}
}

func toolListDir(args map[string]any, root string) toolResult {
	p, _ := args["path"].(string)
	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}
	entries, err := os.ReadDir(abs)
	if err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("读取目录失败：%v", err)}
	}
	var dirs, files []string
	for _, e := range entries {
		name := e.Name()
		if e.IsDir() {
			dirs = append(dirs, name+"/")
		} else {
			files = append(files, name)
		}
	}
	sort.Strings(dirs)
	sort.Strings(files)
	all := append(dirs, files...)
	if len(all) == 0 {
		return toolResult{OK: true, Output: "（空目录）"}
	}
	out := strings.Join(all, "\n")
	if len(all) > listDirLimit {
		out = strings.Join(all[:listDirLimit], "\n") +
			fmt.Sprintf("\n（截断：共 %d 项，只列前 %d 项）", len(all), listDirLimit)
	}
	return toolResult{OK: true, Output: out}
}

// validateGlob / matchGlob：支持 * / ? / [...] 与 **（跨目录段），零第三方依赖。
// - pattern 不含 '/' 时只匹配文件名（path.Base）；
// - pattern 含 '/' 时按 '/' 切段匹配工作区相对路径，其中 "**" 匹配 0 个或多个路径段。
func validateGlob(pattern string) error {
	norm := strings.TrimPrefix(filepath.ToSlash(strings.TrimSpace(pattern)), "./")
	if norm == "" {
		return nil
	}
	for _, seg := range strings.Split(norm, "/") {
		if seg == "**" {
			continue
		}
		if _, err := path.Match(seg, ""); err != nil {
			return err
		}
	}
	return nil
}

func matchGlobSegments(patSegs, pathSegs []string) bool {
	if len(patSegs) == 0 {
		return len(pathSegs) == 0
	}
	if patSegs[0] == "**" {
		// "**" 匹配 0 段（跳过 "**"）或吃掉当前 1 段并继续
		if matchGlobSegments(patSegs[1:], pathSegs) {
			return true
		}
		if len(pathSegs) > 0 {
			return matchGlobSegments(patSegs, pathSegs[1:])
		}
		return false
	}
	if len(pathSegs) == 0 {
		return false
	}
	ok, err := path.Match(patSegs[0], pathSegs[0])
	if err != nil || !ok {
		return false
	}
	return matchGlobSegments(patSegs[1:], pathSegs[1:])
}

func matchGlob(pattern, relSlash string) bool {
	norm := strings.TrimPrefix(filepath.ToSlash(strings.TrimSpace(pattern)), "./")
	if norm == "" {
		return true
	}
	rel := strings.TrimPrefix(filepath.ToSlash(relSlash), "./")
	if !strings.Contains(norm, "/") {
		ok, err := path.Match(norm, path.Base(rel))
		return err == nil && ok
	}
	return matchGlobSegments(strings.Split(norm, "/"), strings.Split(rel, "/"))
}

func toolFindFiles(args map[string]any, root string) toolResult {
	pattern, _ := args["pattern"].(string)
	if err := validateGlob(pattern); err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("pattern 不合法：%v", err)}
	}
	p, _ := args["path"].(string)
	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}
	st, serr := os.Stat(abs)
	if serr != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("目录不可访问：%v", serr)}
	}
	if !st.IsDir() {
		return toolResult{OK: false, Output: "path 不是目录，find_files 需要目录路径"}
	}

	var matched []string
	truncated := false
	rootAbs, _ := filepath.Abs(root)
	err = filepath.WalkDir(abs, func(cur string, d fs.DirEntry, werr error) error {
		if _, lerr := os.Readlink(cur); lerr == nil {
			if !withinRoot(rootAbs, realPathWithin(cur)) {
				if d != nil && d.IsDir() {
					return filepath.SkipDir
				}
				return nil
			}
		}
		if werr != nil || d.IsDir() {
			if d != nil && d.IsDir() {
				if d.Name() == ".git" {
					return filepath.SkipDir
				}
				if relDir, rerr := filepath.Rel(rootAbs, cur); rerr == nil &&
					strings.EqualFold(filepath.ToSlash(relDir), ".ecdi/checkpoints") {
					return filepath.SkipDir
				}
			}
			return nil
		}
		rel := cur
		if r, rerr := filepath.Rel(rootAbs, cur); rerr == nil {
			rel = filepath.ToSlash(r)
		}
		if !matchGlob(pattern, rel) {
			return nil
		}
		if len(matched) >= findFilesLimit {
			truncated = true
			return filepath.SkipAll
		}
		matched = append(matched, rel)
		return nil
	})
	if err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("遍历失败：%v", err)}
	}
	if len(matched) == 0 {
		return toolResult{OK: true, Output: "（无匹配文件）"}
	}
	sort.Strings(matched)
	out := strings.Join(matched, "\n")
	if truncated {
		out += fmt.Sprintf("\n（截断：匹配超过 %d 项，只列前 %d 项）", findFilesLimit, findFilesLimit)
	}
	return toolResult{OK: true, Output: out}
}

func toolGrep(args map[string]any, root string) toolResult {
	pattern, _ := args["pattern"].(string)
	if strings.TrimSpace(pattern) == "" {
		return toolResult{OK: false, Output: "grep 缺少 pattern 参数"}
	}
	re, err := regexp.Compile(pattern)
	if err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("正则不合法：%v", err)}
	}
	fileGlob, _ := args["glob"].(string)
	if err := validateGlob(fileGlob); err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("glob 不合法：%v", err)}
	}
	p, _ := args["path"].(string)
	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}

	var hits []string
	truncated := false
	rootAbs, _ := filepath.Abs(root)
	err = filepath.WalkDir(abs, func(path string, d fs.DirEntry, werr error) error {
		// ★★ 2026-11-02：链接逃逸（与 resolveInWorkspace 同一条边界）。
		//   实测（本机，Go 1.2x）：`WalkDir` **不**跟随 junction——junction 在
		//   `DirEntry.IsDir()` 里是 false，被当成普通文件、`os.ReadFile` 打不开，
		//   所以"整棵走下去"这条不成立。真正的口子是**文件级符号链接**：
		//   它也报成非目录，但 `os.ReadFile` 会跟着它把根外的内容读进来。
		//   ⇒ 对每个重解析点按**真实路径**判一次边界，越界的不读。
		if _, lerr := os.Readlink(path); lerr == nil {
			if !withinRoot(rootAbs, realPathWithin(path)) {
				if d != nil && d.IsDir() {
					return filepath.SkipDir
				}
				return nil
			}
		}
		if werr != nil || d.IsDir() {
			if d != nil && d.IsDir() {
				if d.Name() == ".git" {
					return filepath.SkipDir
				}
				if relDir, rerr := filepath.Rel(rootAbs, path); rerr == nil &&
					strings.EqualFold(filepath.ToSlash(relDir), ".ecdi/checkpoints") {
					return filepath.SkipDir
				}
			}
			return nil
		}
		if len(hits) >= grepHitLimit {
			truncated = true
			return filepath.SkipAll
		}
		rel := path
		if r, rerr := filepath.Rel(rootAbs, path); rerr == nil {
			rel = filepath.ToSlash(r)
		}
		if strings.TrimSpace(fileGlob) != "" && !matchGlob(fileGlob, rel) {
			return nil
		}
		info, ierr := d.Info()
		if ierr != nil || info.Size() > grepSkipBytes {
			return nil // 大文件跳过（不算截断——是规则）
		}
		data, rerr := os.ReadFile(path)
		if rerr != nil || hasNUL(data) {
			return nil
		}
		for i, line := range strings.Split(string(data), "\n") {
			if re.MatchString(line) {
				line = strings.TrimSpace(line)
				if len(line) > 500 {
					// ★ 按**字符**切：`line[:500]` 会把汉字/emoji 切成半个，
					//   模型拿到的是以 U+FFFD 结尾的乱码而不是「截断了」。
					line = safeCut(line, 500) + "…"
				}
				hits = append(hits, fmt.Sprintf("%s:%d: %s", rel, i+1, line))
				if len(hits) >= grepHitLimit {
					truncated = true
					break
				}
			}
		}
		return nil
	})
	if err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("遍历失败：%v", err)}
	}
	if len(hits) == 0 {
		return toolResult{OK: true, Output: "（无命中）"}
	}
	out := strings.Join(hits, "\n")
	if truncated {
		out += fmt.Sprintf("\n（截断：命中超过 %d 条，只列前 %d 条）", grepHitLimit, grepHitLimit)
	}
	return toolResult{OK: true, Output: out}
}

func hasNUL(b []byte) bool {
	if len(b) > binaryProbeLen {
		b = b[:binaryProbeLen]
	}
	return bytes.IndexByte(b, 0) >= 0
}

// ── 写入 / 执行三件（2026-11-04）────────────────────────────────
//
// ★ 为什么现在才加（定位变更）：仓库的两个目的里，「能拿来干活」此前一直
//   被「给 ECDI 采数据」压着。可只读工具面 ⇒ agent 只能看不能改 ⇒ 这个 GUI
//   永远停在演示态。三件补上，才算「人能拿它干活」（docs/positioning.md §1）。

// toolWriteFile：整文件写入（新建或覆盖）。父目录不存在则建——「先建目录再写」
// 是模型最容易漏的一步，让它报错只会白烧一轮。
func toolWriteFile(args map[string]any, root string) toolResult {
	p, _ := args["path"].(string)
	if strings.TrimSpace(p) == "" {
		return toolResult{OK: false, Output: "write_file 缺少 path 参数"}
	}
	// ★ 用 ok 而不是零值：`content` 缺失与 `content: ""` 是两件不同的事，
	//   混起来会让「漏传参数」静默变成「清空文件」——最坏的默认值。
	content, hasContent := args["content"].(string)
	if !hasContent {
		return toolResult{OK: false, Output: `write_file 缺少 content 参数（写空文件请显式传 ""）`}
	}
	if len(content) > writeFileLimit {
		return toolResult{OK: false, Output: fmt.Sprintf(
			"内容过大：%d 字节，上限 %d 字节（大文件请分次写或改用 shell 工具）", len(content), writeFileLimit)}
	}
	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}
	verb := "新建"
	if st, serr := os.Stat(abs); serr == nil {
		if st.IsDir() {
			return toolResult{OK: false, Output: "path 是目录，write_file 只写文件"}
		}
		verb = "覆盖"
	}
	if err := os.MkdirAll(filepath.Dir(abs), 0o755); err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("创建父目录失败：%v", err)}
	}
	if err := os.WriteFile(abs, []byte(content), 0o644); err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("写入失败：%v", err)}
	}
	return toolResult{OK: true, Output: fmt.Sprintf("已%s %s（%d 字节，%d 行）",
		verb, filepath.ToSlash(p), len(content), countLines(content))}
}

type editOp struct {
	oldStr     string
	newStr     string
	replaceAll bool
}

// parseEditOps：统一解析 edit_file 的单处（old_string/new_string）与多处（edits 数组）两种入参。
// 供 toolEditFile、editFileDetail、askPrompt 共用，保证校验与提案预览同源。
func parseEditOps(args map[string]any) ([]editOp, bool, error) {
	if rawEdits, hasEdits := args["edits"]; hasEdits && rawEdits != nil {
		// ★ 2026-11-21：两套入参同时给 = 静默取 edits。那是「二选一」契约下的
		//   最坏默认值：模型以为单处编辑生效、执行与提案预览却各取一套，事后
		//   没人能从结果反推它选了哪套。宁可拒一次让它自己收敛。
		_, hasOld := args["old_string"]
		_, hasNew := args["new_string"]
		if hasOld || hasNew {
			return nil, true, fmt.Errorf("edit_file 的 edits 与 old_string/new_string 二选一，不能同时传" +
				"（同一请求里两套入参会让「执行」与「提案预览」各取一套）")
		}
		list, ok := rawEdits.([]any)
		if !ok {
			return nil, true, fmt.Errorf("edit_file 的 edits 必须是对象数组")
		}
		if len(list) == 0 {
			return nil, true, fmt.Errorf("edit_file 的 edits 不能为空数组")
		}
		ops := make([]editOp, 0, len(list))
		for i, item := range list {
			m, ok := item.(map[string]any)
			if !ok {
				return nil, true, fmt.Errorf("edits[%d] 必须是对象（含 old_string 与 new_string）", i)
			}
			oldStr, ok1 := m["old_string"].(string)
			newStr, ok2 := m["new_string"].(string)
			if !ok1 || !ok2 {
				return nil, true, fmt.Errorf("edits[%d] 需要 old_string 与 new_string 两个字符串参数", i)
			}
			if oldStr == "" {
				return nil, true, fmt.Errorf("edits[%d] 的 old_string 不能为空", i)
			}
			repAll, _ := m["replace_all"].(bool)
			ops = append(ops, editOp{oldStr: oldStr, newStr: newStr, replaceAll: repAll})
		}
		return ops, true, nil
	}
	oldStr, ok1 := args["old_string"].(string)
	newStr, ok2 := args["new_string"].(string)
	if !ok1 || !ok2 {
		return nil, false, fmt.Errorf("edit_file 需要 old_string 与 new_string 两个字符串参数（或传 edits 数组；删除片段时 new_string 传 \"\"）")
	}
	if oldStr == "" {
		return nil, false, fmt.Errorf("old_string 不能为空（空串会匹配一切）；整文件替换请用 write_file")
	}
	replaceAll, _ := args["replace_all"].(bool)
	return []editOp{{oldStr: oldStr, newStr: newStr, replaceAll: replaceAll}}, false, nil
}

// toolEditFile：逐字节精确替换（支持单处或同文件 edits 数组按序原子应用）。
// **唯一匹配**是硬要求——模型给个 `return nil` 这种片段就能同时命中八处，
// 静默改第一处是最难查的一类事故。多处编辑任一项失败 ⇒ 整文件不写入。
func toolEditFile(args map[string]any, root string) toolResult {
	p, _ := args["path"].(string)
	if strings.TrimSpace(p) == "" {
		return toolResult{OK: false, Output: "edit_file 缺少 path 参数"}
	}
	ops, isMulti, perr := parseEditOps(args)
	if perr != nil {
		return toolResult{OK: false, Output: perr.Error()}
	}
	abs, err := resolveInWorkspace(root, p)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}
	info, serr := os.Stat(abs)
	if serr != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("文件不可访问：%v（新建文件请用 write_file）", serr)}
	}
	if info.IsDir() {
		return toolResult{OK: false, Output: "path 是目录，edit_file 只改文件"}
	}
	if info.Size() > editFileLimit {
		return toolResult{OK: false, Output: fmt.Sprintf(
			"文件过大：%d 字节，edit_file 上限 %d 字节（改用 run_command 的脚本化改写）", info.Size(), editFileLimit)}
	}
	data, rerr := os.ReadFile(abs)
	if rerr != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("读取失败：%v", rerr)}
	}
	if hasNUL(data) {
		return toolResult{OK: false, Output: "疑似二进制文件（含 NUL 字节），edit_file 只处理文本"}
	}
	cur := string(data)
	totalReplaced := 0
	firstLine := 0
	for i, op := range ops {
		n := strings.Count(cur, op.oldStr)
		prefix := ""
		if isMulti {
			prefix = fmt.Sprintf("第 %d 处编辑失败（文件未写入）：", i+1)
		}
		switch {
		case n == 0:
			return toolResult{OK: false, Output: fmt.Sprintf(
				"%s未找到 old_string（%d 字节）：匹配是逐字节的，缩进、行尾空格、CRLF/LF 都要与文件一致。先 read_file 看一眼原文再改",
				prefix, len(op.oldStr))}
		case n > 1 && !op.replaceAll:
			return toolResult{OK: false, Output: fmt.Sprintf(
				"%sold_string 在文件中出现 %d 次，不唯一；请带上更多上下文让它唯一，或传 replace_all=true 明确表示改全部",
				prefix, n)}
		}
		if i == 0 {
			firstLine = 1 + strings.Count(cur[:strings.Index(cur, op.oldStr)], "\n")
		}
		limit := 1
		if op.replaceAll {
			limit = -1
		}
		cur = strings.Replace(cur, op.oldStr, op.newStr, limit)
		totalReplaced += n
	}
	if err := os.WriteFile(abs, []byte(cur), info.Mode().Perm()); err != nil {
		return toolResult{OK: false, Output: fmt.Sprintf("写入失败：%v", err)}
	}
	if isMulti {
		return toolResult{OK: true, Output: fmt.Sprintf("已修改 %s：共 %d 项编辑，替换 %d 处",
			filepath.ToSlash(p), len(ops), totalReplaced)}
	}
	return toolResult{OK: true, Output: fmt.Sprintf("已修改 %s：替换 %d 处（首次在第 %d 行；该片段 −%d +%d 行）",
		filepath.ToSlash(p), totalReplaced, firstLine, strings.Count(ops[0].oldStr, "\n"), strings.Count(ops[0].newStr, "\n"))}
}

// toolRunCommand：在工作区根目录跑一条 shell 命令。
//
// ★ L1 沙盒隔离（2026-11-05）：
//   - Windows: CreateJobObject + KILL_ON_JOB_CLOSE + JOB_MEMORY + ACTIVE_PROCESS 限制；
//     进程以 CREATE_SUSPENDED 启动，挂进作业后才恢复（挂接前派生不出逃逸子孙）；
//   - Restricted Token: 剥离管理员/调试等高危特权，以受限令牌运行；
//   - 超时或取消时强杀整个作业对象（含挂接后派生的全部子孙），并补杀根进程；
//   - 令牌/作业任一步失败 ⇒ 命令不执行（fail-closed），不静默降级；
//   - 只有运行者显式传 --sandbox=false 才退回宿主直接执行。
func resolveCommandCwd(args map[string]any, root string) (string, error) {
	raw, _ := args["cwd"].(string)
	if strings.TrimSpace(raw) == "" {
		return root, nil
	}
	abs, err := resolveInWorkspace(root, raw)
	if err != nil {
		return "", err
	}
	st, err := os.Stat(abs)
	if err != nil {
		return "", fmt.Errorf("cwd 目录不可访问：%v", err)
	}
	if !st.IsDir() {
		return "", fmt.Errorf("cwd 不是目录：%s", raw)
	}
	return abs, nil
}

func toolRunCommand(args map[string]any, root string) toolResult {
	command, _ := args["command"].(string)
	if strings.TrimSpace(command) == "" {
		return toolResult{OK: false, Output: "run_command 缺少 command 参数"}
	}
	cwd, err := resolveCommandCwd(args, root)
	if err != nil {
		return toolResult{OK: false, Output: err.Error()}
	}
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
	ctx, cancel := context.WithTimeout(context.Background(), time.Duration(timeout)*time.Second)
	defer cancel()

	return runCommandInSandbox(ctx, command, cwd, timeout, getSandboxConfig())
}

// childEnv：继承环境但**剔除密钥**（见文件头 ③）。
// 上限：ECDI_*_KEY 一族（ECDI_CORE_KEY / ECDI_PROVIDER_<SAN>_KEY）。
func childEnv() []string {
	env := os.Environ()
	out := make([]string, 0, len(env))
	for _, kv := range env {
		name := kv
		if eq := strings.Index(kv, "="); eq >= 0 {
			name = kv[:eq]
		}
		up := strings.ToUpper(name)
		if strings.HasPrefix(up, "ECDI_") && strings.HasSuffix(up, "_KEY") {
			continue
		}
		out = append(out, kv)
	}
	return out
}

// trimOutput：超限时保留头尾各半（错误信息几乎都在尾部，只留头等于把最有用的截掉）。
func trimOutput(s string) string { return trimOutputTo(s, runCmdOutLimit) }

// trimOutputTo：同一条截断语义的可配上限版本。
// ★ 抽出来是为了给 MCP 工具输出复用（mcp.go `clipMCPOutput`）——那些上限
//
//	（24KB 命令输出 / 40KB 读文件）是**本仓纪律**：截断必须显式标注，不能让
//	模型拿着半份结果下结论。MCP 原先没有任何上限，一次大表 dump 就能打爆上下文。
func trimOutputTo(s string, limit int) string {
	if len(s) <= limit {
		return s
	}
	half := limit / 2
	head := safeCut(s, half)
	tail := safeTail(s, half)
	dropped := len(s) - len(head) - len(tail)
	if dropped < 0 {
		dropped = 0
	}
	return head + fmt.Sprintf("\n\n（中间省略 %d 字节）\n\n", dropped) + tail
}

// safeCut：把切点退到 UTF-8 字符边界（续字节 10xxxxxx 一律退），返回前缀。
// safeTail：取约 n 字节的后缀，起点**前进**到字符边界——两处都不能切出半个汉字。
func safeCut(s string, i int) string {
	if i <= 0 {
		return ""
	}
	if i >= len(s) {
		return s
	}
	for i > 0 && s[i]&0xC0 == 0x80 {
		i--
	}
	return s[:i]
}

func safeTail(s string, n int) string {
	if n <= 0 {
		return ""
	}
	if n >= len(s) {
		return s
	}
	start := len(s) - n
	for start < len(s) && s[start]&0xC0 == 0x80 {
		start++
	}
	return s[start:]
}

// countLines：行数（空串 = 0；不以 \n 结尾的最后一行也算一行）。
func countLines(s string) int {
	if s == "" {
		return 0
	}
	n := strings.Count(s, "\n")
	if !strings.HasSuffix(s, "\n") {
		n++
	}
	return n
}

// askPrompt：ask 门的问句（session.go 调用）。
//
// ★ 写/执行三件必须把**要动的东西**摆到人眼前，而 `summarizeArgs` 的 200 字符
//
//	参数摘要对一条长命令不够。问句保持**单行**：GUI 的 ask 行有折叠摘要
//	（UiCommon.cpp AskSummary），多行问句在折叠态会被压成一行，反而不如一开始就
//	写清楚；完整参数仍在工具卡的 args 里（block_start 下发过）。
//
// mcpRef 非 nil = MCP 工具调用：问句用**真实工具名**（hub.Lookup 还原的
// origName）——压缩名 `git_status` 是给模型的，和提案卡里的 `git.status`
// 同屏不一致会让人怀疑是两个东西。查不到（nil）时回落压缩名拆段，仍诚实。
func askPrompt(name string, args map[string]any, raw string, mcpRef *mcpToolRef) string {
	clip := func(s string, n int) string {
		r := []rune(s)
		if len(r) <= n {
			return s
		}
		return string(r[:n]) + "…"
	}
	switch name {
	case "write_file":
		p, _ := args["path"].(string)
		c, _ := args["content"].(string)
		return fmt.Sprintf("允许写入 %s 吗？（整文件覆盖，%d 字节 / %d 行）", p, len(c), countLines(c))
	case "edit_file":
		p, _ := args["path"].(string)
		if ops, isMulti, err := parseEditOps(args); err == nil && isMulti {
			return fmt.Sprintf("允许修改 %s 吗？（同文件 %d 处编辑）", p, len(ops))
		}
		o, _ := args["old_string"].(string)
		nw, _ := args["new_string"].(string)
		return fmt.Sprintf("允许修改 %s 吗？替换「%s」为「%s」",
			p, clip(strings.TrimSpace(o), 60), clip(strings.TrimSpace(nw), 60))
	case "run_command":
		c, _ := args["command"].(string)
		if bg, _ := args["background"].(bool); bg {
			return fmt.Sprintf("允许在后台执行命令吗？%s（不阻塞本轮）", clip(strings.TrimSpace(c), 140))
		}
		return fmt.Sprintf("允许执行命令吗？%s", clip(strings.TrimSpace(c), 160))
	case "task":
		// 正常由 agent.go 的 delegationAskPrompt 出题（它要带预算）；
		// 走到这里说明有人绕过了委派路径，仍要给出可读问句。
		t, _ := args["task"].(string)
		return fmt.Sprintf("允许派一个子代理吗？任务：%s", clip(strings.TrimSpace(t), 120))
	case "web_fetch":
		u, _ := args["url"].(string)
		return fmt.Sprintf("允许抓取网页吗？%s", clip(strings.TrimSpace(u), 160))
	case "memory_save", "memory_delete":
		return memoryAskPrompt(name, args)
	}
	if strings.HasPrefix(name, "mcp__") {
		parts := strings.SplitN(name, "__", 3)
		if len(parts) == 3 {
			toolName := parts[2]
			server := parts[1]
			if mcpRef != nil {
				toolName = mcpRef.origName
				server = mcpRef.serverName
			}
			return fmt.Sprintf("允许调用 MCP 工具 %s（服务：%s）吗？参数：%s",
				toolName, server, summarizeArgs(raw))
		}
	}
	return fmt.Sprintf("允许执行 %s 吗？参数：%s", name, summarizeArgs(raw))
}

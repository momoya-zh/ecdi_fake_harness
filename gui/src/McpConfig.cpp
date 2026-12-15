#include "McpConfig.h"

#include "AppConfig.h"
#include "Json.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <sstream>
#include <system_error>

namespace mcpcfg {

namespace {

std::filesystem::path& MutableGlobalTestPath() {
    static std::filesystem::path p;
    return p;
}

std::string TrimCopy(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

std::string LowerCopy(std::string s) {
    for (char& ch : s) {
        ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    }
    return s;
}

bool HasControlChars(const std::string& s) {
    for (unsigned char c : s) {
        if (c < 0x20 || c == 0x7f) return true;
    }
    return false;
}

bool IsValidHttpUrl(const std::string& rawUrl, std::string& outError) {
    const std::string lower = LowerCopy(rawUrl);
    size_t hostStart = 0;
    if (lower.rfind("http://", 0) == 0) {
        hostStart = 7;
    } else if (lower.rfind("https://", 0) == 0) {
        hostStart = 8;
    } else {
        outError = "url 只支持 http:// 或 https://";
        return false;
    }
    size_t slash = rawUrl.find('/', hostStart);
    std::string host = (slash == std::string::npos)
                           ? rawUrl.substr(hostStart)
                           : rawUrl.substr(hostStart, slash - hostStart);
    if (TrimCopy(host).empty()) {
        outError = "url 缺少 host";
        return false;
    }
    return true;
}

bool ParseServerObject(const std::string& name, const json::Value& obj,
                       McpServerEntry& out, std::string& outError) {
    if (!obj.IsObject()) {
        outError = "服务 \"" + name + "\" 的配置必须是 JSON 对象";
        return false;
    }
    out = McpServerEntry{};
    out.name = TrimCopy(name);
    out.command = TrimCopy(obj.GetString("command"));
    out.url = TrimCopy(obj.GetString("url"));
    std::string tr = TrimCopy(obj.GetString("transport"));
    if (tr.empty()) {
        tr = TrimCopy(obj.GetString("type"));
    }
    tr = LowerCopy(tr);
    if (tr == "streamable-http" || tr == "streamable_http") {
        tr = "http";
    }
    if (tr.empty()) {
        tr = !out.url.empty() ? "http" : "stdio";
    }
    out.transport = tr;
    out.disabled = obj.GetBool("disabled", false);
    if (const json::Value* t = obj.Find("timeout")) {
        if (!t->IsNumber()) {
            outError = "服务 \"" + out.name + "\" 的 timeout 必须是数字";
            return false;
        }
        out.hasTimeout = true;
        out.timeoutSec = t->number;
    }
    if (const json::Value* argsVal = obj.Find("args")) {
        if (!argsVal->IsArray()) {
            outError = "服务 \"" + out.name + "\" 的 args 必须是数组";
            return false;
        }
        for (const auto& item : argsVal->array) {
            if (!item.IsString()) {
                outError = "服务 \"" + out.name + "\" 的 args 元素必须是字符串";
                return false;
            }
            out.args.push_back(item.text);
        }
    }
    if (const json::Value* envVal = obj.Find("env")) {
        if (!envVal->IsObject()) {
            outError = "服务 \"" + out.name + "\" 的 env 必须是对象";
            return false;
        }
        for (const auto& kv : envVal->object) {
            if (!kv.second.IsString()) {
                outError = "服务 \"" + out.name + "\" 的 env 值必须是字符串";
                return false;
            }
            out.env[kv.first] = kv.second.text;
        }
    }
    if (const json::Value* hdrVal = obj.Find("headers")) {
        if (!hdrVal->IsObject()) {
            outError = "服务 \"" + out.name + "\" 的 headers 必须是对象";
            return false;
        }
        for (const auto& kv : hdrVal->object) {
            if (!kv.second.IsString()) {
                outError = "服务 \"" + out.name + "\" 的 headers 值必须是字符串";
                return false;
            }
            out.headers[kv.first] = kv.second.text;
        }
    }
    return ValidateEntry(out, outError);
}

json::Value EntryToJson(const McpServerEntry& e) {
    json::Value obj;
    obj.type = json::Value::Type::Object;
    const std::string tr = LowerCopy(TrimCopy(e.transport));
    if (tr == "http" || tr == "sse") {
        json::Value u;
        u.type = json::Value::Type::String;
        u.text = e.url;
        obj.object["url"] = std::move(u);

        json::Value t;
        t.type = json::Value::Type::String;
        t.text = tr;
        obj.object["transport"] = std::move(t);

        if (!e.headers.empty()) {
            json::Value h;
            h.type = json::Value::Type::Object;
            for (const auto& kv : e.headers) {
                json::Value v;
                v.type = json::Value::Type::String;
                v.text = kv.second;
                h.object[kv.first] = std::move(v);
            }
            obj.object["headers"] = std::move(h);
        }
    } else {
        json::Value cmd;
        cmd.type = json::Value::Type::String;
        cmd.text = e.command;
        obj.object["command"] = std::move(cmd);

        if (!e.args.empty()) {
            json::Value arr;
            arr.type = json::Value::Type::Array;
            for (const auto& a : e.args) {
                json::Value v;
                v.type = json::Value::Type::String;
                v.text = a;
                arr.array.push_back(std::move(v));
            }
            obj.object["args"] = std::move(arr);
        }
        if (!e.env.empty()) {
            json::Value envObj;
            envObj.type = json::Value::Type::Object;
            for (const auto& kv : e.env) {
                json::Value v;
                v.type = json::Value::Type::String;
                v.text = kv.second;
                envObj.object[kv.first] = std::move(v);
            }
            obj.object["env"] = std::move(envObj);
        }
    }
    if (e.disabled) {
        json::Value d;
        d.type = json::Value::Type::Bool;
        d.boolean = true;
        obj.object["disabled"] = std::move(d);
    }
    if (e.hasTimeout) {
        json::Value t;
        t.type = json::Value::Type::Number;
        t.number = e.timeoutSec;
        obj.object["timeout"] = std::move(t);
    }
    return obj;
}

}  // namespace

std::filesystem::path GlobalConfigPath() {
    if (!MutableGlobalTestPath().empty()) {
        return MutableGlobalTestPath();
    }
    return AppConfig::DefaultDir() / "mcp.json";
}

void SetGlobalConfigPathForTesting(const std::filesystem::path& p) {
    MutableGlobalTestPath() = p;
}

std::filesystem::path WorkspaceConfigPath(const std::filesystem::path& workspaceRoot) {
    std::error_code ec;
    const auto p1 = workspaceRoot / ".ecdi" / "mcp.json";
    if (std::filesystem::exists(p1, ec)) return p1;
    const auto p2 = workspaceRoot / "mcp.json";
    if (std::filesystem::exists(p2, ec)) return p2;
    return p1;
}

bool LoadConfig(const std::filesystem::path& path, McpConfigDoc& outDoc,
                bool& outExists, std::string& outError) {
    outDoc = McpConfigDoc{};
    outError.clear();
    std::error_code ec;
    outExists = std::filesystem::exists(path, ec);
    if (!outExists) {
        return true;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        outError = "无法读取配置文件";
        return false;
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    std::string raw = ss.str();
    if (raw.size() >= 3 &&
        static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }
    if (TrimCopy(raw).empty()) {
        return true;
    }
    json::Value root;
    std::string parseErr;
    if (!json::Parse(raw, root, parseErr)) {
        outError = "JSON 解析失败: " + parseErr;
        return false;
    }
    if (!root.IsObject()) {
        outError = "mcp.json 顶层必须是 JSON 对象";
        return false;
    }
    const json::Value* servers = root.Find("mcpServers");
    if (!servers) {
        return true;
    }
    if (!servers->IsObject()) {
        outError = "mcpServers 必须是 JSON 对象";
        return false;
    }
    for (const auto& kv : servers->object) {
        McpServerEntry entry;
        if (!ParseServerObject(kv.first, kv.second, entry, outError)) {
            return false;
        }
        outDoc.servers[entry.name] = std::move(entry);
    }
    return true;
}

bool SaveConfig(const std::filesystem::path& path, const McpConfigDoc& doc,
                std::string& outError) {
    outError.clear();
    std::error_code ec;
    if (!path.parent_path().empty()) {
        std::filesystem::create_directories(path.parent_path(), ec);
        if (ec) {
            outError = "创建配置目录失败: " + ec.message();
            return false;
        }
    }
    json::Value root;
    root.type = json::Value::Type::Object;
    json::Value servers;
    servers.type = json::Value::Type::Object;
    for (const auto& kv : doc.servers) {
        servers.object[kv.first] = EntryToJson(kv.second);
    }
    root.object["mcpServers"] = std::move(servers);

    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        outError = "无法写入配置文件";
        return false;
    }
    out << root.Pretty(2) << "\n";
    if (!out) {
        outError = "写入配置文件失败";
        return false;
    }
    return true;
}

bool ValidateEntry(const McpServerEntry& entry, std::string& outError) {
    outError.clear();
    const std::string name = TrimCopy(entry.name);
    if (name.empty()) {
        outError = "服务名不能为空";
        return false;
    }
    if (HasControlChars(name)) {
        outError = "服务名不能包含控制字符";
        return false;
    }
    const std::string tr = LowerCopy(TrimCopy(entry.transport));
    const std::string cmd = TrimCopy(entry.command);
    const std::string url = TrimCopy(entry.url);
    if (entry.hasTimeout && entry.timeoutSec < 0.0) {
        outError = "timeout 不能为负数";
        return false;
    }
    if (tr == "stdio") {
        if (cmd.empty()) {
            outError = "stdio 服务必须填写 command";
            return false;
        }
        if (!url.empty()) {
            outError = "stdio 服务不能同时填写 url";
            return false;
        }
        if (!entry.headers.empty()) {
            outError = "stdio 服务不能填写 headers（请用 env）";
            return false;
        }
        return true;
    }
    if (tr == "http" || tr == "sse") {
        if (url.empty()) {
            outError = tr + " 服务必须填写 url";
            return false;
        }
        if (!cmd.empty() || !entry.args.empty() || !entry.env.empty()) {
            outError = tr + " 服务不能同时填写 command / args / env";
            return false;
        }
        return IsValidHttpUrl(url, outError);
    }
    outError = "未知传输类型（仅支持 stdio / http / sse）";
    return false;
}

bool ParseImportJson(const std::string& text,
                     std::map<std::string, McpServerEntry>& outServers,
                     std::string& outError) {
    outServers.clear();
    outError.clear();
    std::string raw = TrimCopy(text);
    if (raw.empty()) {
        outError = "请粘贴 MCP JSON 配置";
        return false;
    }
    json::Value root;
    std::string parseErr;
    if (!json::Parse(raw, root, parseErr)) {
        outError = "JSON 解析失败: " + parseErr;
        return false;
    }
    if (!root.IsObject()) {
        outError = "粘贴内容必须是 JSON 对象";
        return false;
    }
    const json::Value* target = root.Find("mcpServers");
    if (!target) {
        target = root.Find("servers");
    }
    if (!target) {
        target = &root;
    }
    if (!target->IsObject() || target->object.empty()) {
        outError = "未找到有效的服务定义（需要 {\"mcpServers\": {...}} 或 {\"name\": {...}}）";
        return false;
    }
    for (const auto& kv : target->object) {
        McpServerEntry entry;
        if (!ParseServerObject(kv.first, kv.second, entry, outError)) {
            return false;
        }
        outServers[entry.name] = std::move(entry);
    }
    return true;
}

std::string FormatArgsLines(const std::vector<std::string>& args) {
    std::string out;
    for (size_t i = 0; i < args.size(); ++i) {
        if (i > 0) out += "\n";
        out += args[i];
    }
    return out;
}

std::vector<std::string> ParseArgsLines(const std::string& text) {
    std::vector<std::string> out;
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        std::string t = TrimCopy(line);
        if (!t.empty()) {
            out.push_back(std::move(t));
        }
    }
    return out;
}

std::string FormatEnvLines(const std::map<std::string, std::string>& env) {
    std::string out;
    bool first = true;
    for (const auto& kv : env) {
        if (!first) out += "\n";
        first = false;
        out += kv.first + "=" + kv.second;
    }
    return out;
}

bool ParseEnvLines(const std::string& text,
                   std::map<std::string, std::string>& out,
                   std::string& outError) {
    out.clear();
    outError.clear();
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        std::string t = TrimCopy(line);
        if (t.empty()) continue;
        size_t eq = t.find('=');
        if (eq == std::string::npos || eq == 0) {
            outError = "env 行格式应为 KEY=VALUE：" + t;
            return false;
        }
        std::string k = TrimCopy(t.substr(0, eq));
        std::string v = TrimCopy(t.substr(eq + 1));
        if (k.empty()) {
            outError = "env 键名不能为空";
            return false;
        }
        out[k] = v;
    }
    return true;
}

std::string FormatHeadersLines(const std::map<std::string, std::string>& headers) {
    std::string out;
    bool first = true;
    for (const auto& kv : headers) {
        if (!first) out += "\n";
        first = false;
        out += kv.first + ": " + kv.second;
    }
    return out;
}

bool ParseHeadersLines(const std::string& text,
                       std::map<std::string, std::string>& out,
                       std::string& outError) {
    out.clear();
    outError.clear();
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        std::string t = TrimCopy(line);
        if (t.empty()) continue;
        size_t sep = t.find(':');
        if (sep == std::string::npos) {
            sep = t.find('=');
        }
        if (sep == std::string::npos || sep == 0) {
            outError = "headers 行格式应为 Key: Value：" + t;
            return false;
        }
        std::string k = TrimCopy(t.substr(0, sep));
        std::string v = TrimCopy(t.substr(sep + 1));
        if (k.empty()) {
            outError = "header 键名不能为空";
            return false;
        }
        out[k] = v;
    }
    return true;
}

std::vector<McpPreset> BuiltinPresets(const std::string& workspaceUtf8) {
    const std::string ws = TrimCopy(workspaceUtf8).empty() ? "D:\\workspace" : workspaceUtf8;
    std::vector<McpPreset> out;

    {
        McpPreset p;
        p.id = "filesystem";
        p.label = "Filesystem";
        p.description = "本地目录读写 MCP";
        p.entry.name = "filesystem";
        p.entry.transport = "stdio";
        p.entry.command = "npx";
        p.entry.args = {"-y", "@modelcontextprotocol/server-filesystem", ws};
        out.push_back(std::move(p));
    }
    {
        McpPreset p;
        p.id = "github";
        p.label = "GitHub";
        p.description = "GitHub 仓库/Issue/PR MCP";
        p.entry.name = "github";
        p.entry.transport = "stdio";
        p.entry.command = "npx";
        p.entry.args = {"-y", "@modelcontextprotocol/server-github"};
        p.entry.env["GITHUB_PERSONAL_ACCESS_TOKEN"] = "";
        out.push_back(std::move(p));
    }
    {
        McpPreset p;
        p.id = "tavily";
        p.label = "Tavily 搜索";
        p.description = "Tavily 联网搜索 MCP";
        p.entry.name = "tavily";
        p.entry.transport = "stdio";
        p.entry.command = "npx";
        p.entry.args = {"-y", "tavily-mcp@latest"};
        p.entry.env["TAVILY_API_KEY"] = "";
        out.push_back(std::move(p));
    }
    {
        McpPreset p;
        p.id = "http";
        p.label = "HTTP 远程";
        p.description = "Streamable HTTP MCP";
        p.entry.name = "remote";
        p.entry.transport = "http";
        p.entry.url = "https://mcp.example.com/mcp";
        p.entry.headers["Authorization"] = "Bearer <token>";
        out.push_back(std::move(p));
    }
    {
        McpPreset p;
        p.id = "sse";
        p.label = "SSE 远程";
        p.description = "Legacy HTTP+SSE MCP";
        p.entry.name = "legacy-sse";
        p.entry.transport = "sse";
        p.entry.url = "https://mcp.example.com/sse";
        p.entry.headers["Authorization"] = "Bearer <token>";
        out.push_back(std::move(p));
    }
    return out;
}

}  // namespace mcpcfg

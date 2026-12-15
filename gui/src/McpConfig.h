#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace mcpcfg {

enum class McpScope {
    Workspace,
    Global,
};

struct McpServerEntry {
    std::string name;
    std::string transport = "stdio";   // "stdio" | "http" | "sse"
    std::string command;
    std::vector<std::string> args;
    std::map<std::string, std::string> env;
    std::string url;
    std::map<std::string, std::string> headers;
    bool disabled = false;
    bool hasTimeout = false;
    double timeoutSec = 0.0;
};

struct McpConfigDoc {
    std::map<std::string, McpServerEntry> servers;
};

struct McpPreset {
    std::string id;
    std::string label;
    std::string description;
    McpServerEntry entry;
};

std::filesystem::path GlobalConfigPath();
void SetGlobalConfigPathForTesting(const std::filesystem::path& p);
std::filesystem::path WorkspaceConfigPath(const std::filesystem::path& workspaceRoot);

bool LoadConfig(const std::filesystem::path& path, McpConfigDoc& outDoc,
                bool& outExists, std::string& outError);
bool SaveConfig(const std::filesystem::path& path, const McpConfigDoc& doc,
                std::string& outError);

bool ValidateEntry(const McpServerEntry& entry, std::string& outError);
bool ParseImportJson(const std::string& text,
                     std::map<std::string, McpServerEntry>& outServers,
                     std::string& outError);

std::string FormatArgsLines(const std::vector<std::string>& args);
std::vector<std::string> ParseArgsLines(const std::string& text);

std::string FormatEnvLines(const std::map<std::string, std::string>& env);
bool ParseEnvLines(const std::string& text,
                   std::map<std::string, std::string>& out,
                   std::string& outError);

std::string FormatHeadersLines(const std::map<std::string, std::string>& headers);
bool ParseHeadersLines(const std::string& text,
                       std::map<std::string, std::string>& out,
                       std::string& outError);

std::vector<McpPreset> BuiltinPresets(const std::string& workspaceUtf8);

}  // namespace mcpcfg

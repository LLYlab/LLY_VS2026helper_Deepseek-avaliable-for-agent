#define _CRT_SECURE_NO_WARNINGS
#pragma comment(linker, "/SUBSYSTEM:WINDOWS")
#define WIN32_LEAN_AND_MEAN
#define CPPHTTPLIB_OPENSSL_SUPPORT

#include <windows.h>
#include <shellapi.h>
#include <string>
#include <thread>
#include <atomic>
#include <sstream>
#include <fstream>
#include <iostream>
#include <algorithm>
#include <random>
#include <memory>
#include <chrono>
#include <iomanip>

#include "httplib.h"
#include "json.hpp"

using json = nlohmann::json;

// ==================== 配置 ====================
static const std::string DEEPSEEK_API_KEY = "sk-1145141919810jiadehsabibushizhend666";
static const int BRIDGE_PORT = 11434;

// ==================== 日志 ====================
std::string GetLogFilePath() {
    char exePath[MAX_PATH];
    GetModuleFileNameA(NULL, exePath, MAX_PATH);
    std::string path(exePath);
    size_t pos = path.find_last_of("\\/");
    if (pos != std::string::npos) path = path.substr(0, pos + 1);
    return path + "deepseek_bridge.log";
}

void Log(const std::string& level, const std::string& msg) {
    auto now = std::chrono::system_clock::now();
    auto time_t = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()) % 1000;
    std::tm tm;
    localtime_s(&tm, &time_t);
    std::ostringstream oss;
    oss << std::put_time(&tm, "%Y-%m-%d %H:%M:%S") << "." << std::setfill('0') << std::setw(3) << ms.count();
    std::string timestamp = oss.str();

    std::string fullMsg = "[" + timestamp + "] [" + level + "] " + msg;
    OutputDebugStringA(("DeepSeekBridge: " + fullMsg + "\n").c_str());

    std::ofstream logFile(GetLogFilePath(), std::ios::app);
    if (logFile.is_open()) logFile << fullMsg << std::endl;
}

// ==================== 模型映射 ====================
std::string MapModelName(const std::string& requested) {
    std::string lower = requested;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (lower == "deepseek-chat") return "deepseek-v4-flash";
    if (lower == "deepseek-reasoner") return "deepseek-v4-pro";
    if (lower == "deepseek-v4-flash" || lower == "deepseek-v4-pro") return lower;
    return "deepseek-v4-flash";
}

// ==================== 创建 HTTPS 客户端 ====================
std::unique_ptr<httplib::SSLClient> CreateDeepSeekClient() {
    auto client = std::make_unique<httplib::SSLClient>("api.deepseek.com");
    client->enable_server_certificate_verification(false);
    client->set_read_timeout(120);
    client->set_write_timeout(120);
    return client;
}

// ==================== 统一处理请求（非流式） ====================
void HandleAnyCompletions(const httplib::Request& req, httplib::Response& res) {
    Log("INFO", "=== Request received: " + req.path + " ===");
    Log("INFO", "Body: " + req.body);

    try {
        auto openai_req = json::parse(req.body);

        // 模型映射
        if (openai_req.contains("model")) {
            std::string orig = openai_req["model"];
            std::string mapped = MapModelName(orig);
            if (mapped != orig) openai_req["model"] = mapped;
        } else {
            openai_req["model"] = "deepseek-v4-flash";
        }

        // 验证 messages
        if (!openai_req.contains("messages") || !openai_req["messages"].is_array()) {
            res.status = 400;
            res.set_content(R"({"error":"Missing 'messages'"})", "application/json");
            Log("ERROR", "Missing messages");
            return;
        }

        // 限制 max_tokens
        if (openai_req.contains("max_tokens") && openai_req["max_tokens"].get<int>() > 384000) {
            openai_req["max_tokens"] = 384000;
        }

        // ★★★ 强制非流式，并移除 stream_options ★★★
        openai_req["stream"] = false;
        if (openai_req.contains("stream_options")) {
            openai_req.erase("stream_options");
            Log("INFO", "Removed stream_options");
        }

        // 转发到 DeepSeek
        auto client = CreateDeepSeekClient();
        httplib::Headers headers = {
            {"Authorization", "Bearer " + DEEPSEEK_API_KEY},
            {"Content-Type", "application/json"}
        };

        Log("INFO", "Forwarding to DeepSeek...");
        auto resp = client->Post("/v1/chat/completions", headers, openai_req.dump(), "application/json");

        if (!resp) {
            Log("ERROR", "API unreachable");
            res.status = 500;
            res.set_content(R"({"error":"API unreachable"})", "application/json");
            return;
        }

        Log("INFO", "DeepSeek response status: " + std::to_string(resp->status));

        if (resp->status != 200) {
            std::string err = "DeepSeek API 错误 (HTTP " + std::to_string(resp->status) + "):\n" + resp->body;
            Log("ERROR", err);
            MessageBoxA(NULL, err.c_str(), "错误", MB_OK);
            res.status = resp->status;
            res.set_content(resp->body, "application/json");
            return;
        }

        auto openai_resp = json::parse(resp->body);
        Log("INFO", "DeepSeek response: " + openai_resp.dump());

        // ★★★ 转换为 Ollama 格式 ★★★
        json ollama_resp;
        ollama_resp["model"] = openai_req.value("model", "deepseek-v4-flash");

        if (openai_resp.contains("choices") && !openai_resp["choices"].empty()) {
            auto& choice = openai_resp["choices"][0];
            auto& msg = choice["message"];

            ollama_resp["message"]["role"] = msg.value("role", "assistant");
            ollama_resp["message"]["content"] = msg.value("content", "");

            // ★★★ 转换 tool_calls ★★★
            if (msg.contains("tool_calls") && !msg["tool_calls"].empty()) {
                ollama_resp["message"]["tool_calls"] = json::array();
                for (auto& tc : msg["tool_calls"]) {
                    json call;
                    call["id"] = tc.value("id", "call_" + std::to_string(std::rand()));
                    call["type"] = tc.value("type", "function");
                    call["function"]["name"] = tc["function"].value("name", "");
                    call["function"]["arguments"] = tc["function"].value("arguments", "{}");
                    ollama_resp["message"]["tool_calls"].push_back(call);
                }
                ollama_resp["done_reason"] = "tool_calls";
            } else {
                ollama_resp["done_reason"] = choice.value("finish_reason", "stop");
            }

            if (openai_resp.contains("usage")) {
                ollama_resp["usage"] = openai_resp["usage"];
            }
        }
        ollama_resp["done"] = true;

        Log("INFO", "Ollama response: " + ollama_resp.dump());
        res.set_content(ollama_resp.dump(), "application/json");
        Log("INFO", "Response sent successfully");

    } catch (const std::exception& e) {
        Log("ERROR", "Exception: " + std::string(e.what()));
        MessageBoxA(NULL, e.what(), "异常", MB_OK);
        res.status = 400;
        res.set_content(R"({"error":")" + std::string(e.what()) + R"("})", "application/json");
    }
}

// ==================== 模拟 /v1/models ====================
void HandleV1Models(const httplib::Request&, httplib::Response& res) {
    json models = {
        {"object", "list"},
        {"data", {
            {{"id", "deepseek-v4-flash"}, {"object", "model"}, {"created", 1700000000}, {"owned_by", "deepseek"}},
            {{"id", "deepseek-v4-pro"}, {"object", "model"}, {"created", 1700000000}, {"owned_by", "deepseek"}}
        }}
    };
    res.set_content(models.dump(), "application/json");
}

// ==================== 模拟 /api/tags ====================
void HandleTags(const httplib::Request&, httplib::Response& res) {
    json tags = {
        {"models", {
            {{"name", "deepseek-v4-flash"}, {"modified_at", "2025-01-01T00:00:00Z"}, {"size", 0}, {"capabilities", {{"tools", true}}}},
            {{"name", "deepseek-v4-pro"}, {"modified_at", "2025-01-01T00:00:00Z"}, {"size", 0}, {"capabilities", {{"tools", true}}}}
        }}
    };
    res.set_content(tags.dump(), "application/json");
}

// ==================== 模拟 /api/show ====================
void HandleShow(const httplib::Request&, httplib::Response& res) {
    json show = {
        {"model", "deepseek-v4-flash"},
        {"modified_at", "2025-01-01T00:00:00Z"},
        {"size", 0},
        {"details", {{"family", "deepseek"}, {"parameter_size", "70B"}, {"context_length", 1000000}}},
        {"capabilities", {{"tools", true}}}
    };
    res.set_content(show.dump(), "application/json");
}

// ==================== HTTP 服务器 ====================
void RunHttpServer() {
    auto server = std::make_unique<httplib::Server>();

    server->Get("/test", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("DeepSeek Bridge is running!", "text/plain");
    });
    server->Get("/", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("DeepSeek Bridge v2.0 (Ollama format)", "text/plain");
    });

    server->Post("/v1/chat/completions", HandleAnyCompletions);
    server->Post("/api/chat", HandleAnyCompletions);
    server->Get("/v1/models", HandleV1Models);
    server->Get("/api/tags", HandleTags);
    server->Post("/api/show", HandleShow);

    Log("INFO", "Bridge listening on port " + std::to_string(BRIDGE_PORT));
    server->listen("127.0.0.1", BRIDGE_PORT);
    Log("INFO", "Server stopped.");
}

// ==================== 托盘窗口 ====================
static NOTIFYICONDATAW g_nid = {};
static std::atomic<bool> g_running = true;

LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        g_nid.cbSize = sizeof(NOTIFYICONDATAW);
        g_nid.hWnd = hWnd;
        g_nid.uID = 1;
        g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        g_nid.uCallbackMessage = WM_APP + 1;
        g_nid.hIcon = LoadIcon(NULL, IDI_APPLICATION);
        wcscpy_s(g_nid.szTip, L"DeepSeek V4 Bridge");
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        break;
    }
    case WM_APP + 1:
        if (lParam == WM_RBUTTONUP) {
            POINT pt;
            GetCursorPos(&pt);
            HMENU hMenu = CreatePopupMenu();
            AppendMenuW(hMenu, MF_STRING, 1, L"显示状态");
            AppendMenuW(hMenu, MF_STRING, 2, L"退出");
            SetForegroundWindow(hWnd);
            TrackPopupMenu(hMenu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, hWnd, NULL);
            PostMessage(hWnd, WM_NULL, 0, 0);
            DestroyMenu(hMenu);
        }
        break;
    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case 1:
            MessageBoxW(hWnd,
                L"DeepSeek V4 Bridge (Ollama 格式)\n"
                L"模型: deepseek-v4-flash, deepseek-v4-pro\n"
                L"支持 Tool Calls\n"
                L"监听端口: 11434\n"
                L"测试: http://localhost:11434/test",
                L"状态", MB_OK);
            break;
        case 2:
            g_running = false;
            DestroyWindow(hWnd);
            break;
        }
        break;
    case WM_DESTROY:
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        break;
    default:
        return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
    return 0;
}

// ==================== WinMain ====================
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    Log("INFO", "========== Bridge started ==========");
    if (DEEPSEEK_API_KEY.empty()) {
        Log("ERROR", "API Key is empty");
        MessageBoxW(NULL, L"请设置有效的 DEEPSEEK_API_KEY！", L"配置错误", MB_OK | MB_ICONERROR);
        return 1;
    }

    Log("INFO", "API Key: " + DEEPSEEK_API_KEY.substr(0, 10) + "...");
    Log("INFO", "Log file: " + GetLogFilePath());

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"DeepSeekBridgeClass";
    if (!RegisterClassExW(&wc)) {
        Log("ERROR", "Window class registration failed");
        MessageBoxW(NULL, L"窗口类注册失败", L"错误", MB_OK | MB_ICONERROR);
        return 1;
    }

    HWND hWnd = CreateWindowExW(0, wc.lpszClassName, L"DeepSeek Bridge",
                                WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                400, 200, NULL, NULL, hInstance, NULL);
    if (!hWnd) {
        Log("ERROR", "Window creation failed");
        MessageBoxW(NULL, L"窗口创建失败", L"错误", MB_OK | MB_ICONERROR);
        return 1;
    }

    std::thread(RunHttpServer).detach();
    Log("INFO", "HTTP server thread started");

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    Log("INFO", "========== Bridge exited ==========");
    return 0;
}

#define DEEPSEEK_API_KEY "sk-你的新API密钥"
#define DEEPSEEK_BASE_URL "https://api.deepseek.com"
#define BRIDGE_PORT 11434
//没错，上面是设置，请用你的API key
//---------------------------------------------------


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
#include <memory>

#include "httplib.h"
#include "json.hpp"

using json = nlohmann::json;

static std::atomic<bool> g_running = true;
static NOTIFYICONDATAW g_nid = {};

void Log(const std::string& msg) {
    OutputDebugStringA(("DeepSeekBridge: " + msg + "\n").c_str());
    char userProfile[MAX_PATH];
    DWORD len = GetEnvironmentVariableA("USERPROFILE", userProfile, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        std::string logPath = std::string(userProfile) + "\\deepseek_bridge.log";
        std::ofstream logFile(logPath, std::ios::app);
        if (logFile.is_open()) logFile << msg << std::endl;
    }
}

std::string MapModelName(const std::string& requested) {
    std::string lower = requested;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    if (lower == "deepseek-chat") return "deepseek-v4-flash";
    if (lower == "deepseek-reasoner") return "deepseek-v4-pro";
    if (lower == "deepseek-v4-flash" || lower == "deepseek-v4-pro") return lower;
    return "deepseek-v4-flash";
}

std::unique_ptr<httplib::SSLClient> CreateDeepSeekClient() {
    auto client = std::make_unique<httplib::SSLClient>("api.deepseek.com");
    client->enable_server_certificate_verification(false);
    client->set_read_timeout(120);
    client->set_write_timeout(120);
    return client;
}

void HandleOpenAICompletions(const httplib::Request& req, httplib::Response& res) {
    Log("=== Received request: " + req.path + " ===");
    Log("Body: " + req.body);

    try {
        auto openai_req = json::parse(req.body);

        if (openai_req.contains("model")) {
            std::string orig = openai_req["model"];
            std::string mapped = MapModelName(orig);
            if (mapped != orig) {
                openai_req["model"] = mapped;
                Log("Mapped model: " + orig + " → " + mapped);
            }
        } else {
            openai_req["model"] = "deepseek-v4-flash";
        }

        if (!openai_req.contains("messages") || !openai_req["messages"].is_array()) {
            res.status = 400;
            res.set_content(R"({"error":"Missing 'messages' field"})", "application/json");
            Log("Error: Missing messages");
            return;
        }

        if (openai_req.contains("max_tokens")) {
            int max_tokens = openai_req["max_tokens"];
            if (max_tokens > 384000) {
                openai_req["max_tokens"] = 384000;
                Log("Clamped max_tokens to 384000");
            }
        }

        auto client = CreateDeepSeekClient();
        httplib::Headers headers = {
            {"Authorization", "Bearer " DEEPSEEK_API_KEY},
            {"Content-Type", "application/json"}
        };

        bool stream = openai_req.value("stream", false);
        Log("Forwarding to DeepSeek...");
        auto resp = client->Post("/v1/chat/completions", headers, openai_req.dump(), "application/json");

        if (!resp) {
            Log("API unreachable");
            res.status = 500;
            res.set_content(R"({"error":"API unreachable"})", "application/json");
            MessageBoxA(NULL, "无法连接 DeepSeek API，请检查网络", "错误", MB_OK | MB_ICONERROR);
            return;
        }

        Log("Response status: " + std::to_string(resp->status));

        if (resp->status != 200) {
            std::string errMsg = "DeepSeek API 错误 (HTTP " + std::to_string(resp->status) + "):\n" + resp->body;
            Log("Error: " + errMsg);
            MessageBoxA(NULL, errMsg.c_str(), "DeepSeek Bridge 错误", MB_OK | MB_ICONERROR);
            res.status = resp->status;
            res.set_content(resp->body, "application/json");
            return;
        }

        if (stream) {
            res.set_content(resp->body, "text/event-stream");
            res.set_header("Cache-Control", "no-cache");
        } else {
            res.set_content(resp->body, "application/json");
        }
        Log("Request successful");

    } catch (const std::exception& e) {
        std::string err = "异常: " + std::string(e.what());
        Log("Exception: " + err);
        MessageBoxA(NULL, err.c_str(), "桥接程序异常", MB_OK | MB_ICONERROR);
        res.status = 400;
        res.set_content(R"({"error":")" + std::string(e.what()) + R"("})", "application/json");
    }
}

void HandleOllamaChat(const httplib::Request& req, httplib::Response& res) {
    Log("=== Ollama chat request ===");
    try {
        auto ollama_req = json::parse(req.body);
        std::string model = ollama_req.value("model", "deepseek-v4-flash");
        std::string deepseek_model = MapModelName(model);

        json openai_payload;
        openai_payload["model"] = deepseek_model;
        openai_payload["messages"] = ollama_req.value("messages", json::array());
        openai_payload["stream"] = false;
        if (ollama_req.contains("max_tokens")) openai_payload["max_tokens"] = ollama_req["max_tokens"];
        if (ollama_req.contains("temperature")) openai_payload["temperature"] = ollama_req["temperature"];
        if (ollama_req.contains("top_p")) openai_payload["top_p"] = ollama_req["top_p"];
        if (ollama_req.contains("tools")) openai_payload["tools"] = ollama_req["tools"];
        if (ollama_req.contains("tool_choice")) openai_payload["tool_choice"] = ollama_req["tool_choice"];

        auto client = CreateDeepSeekClient();
        httplib::Headers headers = {
            {"Authorization", "Bearer " DEEPSEEK_API_KEY},
            {"Content-Type", "application/json"}
        };
        auto resp = client->Post("/v1/chat/completions", headers, openai_payload.dump(), "application/json");

        if (resp && resp->status == 200) {
            auto openai_resp = json::parse(resp->body);
            json ollama_resp;
            if (openai_resp.contains("choices") && !openai_resp["choices"].empty()) {
                auto& choice = openai_resp["choices"][0];
                auto& msg = choice["message"];
                ollama_resp["message"]["role"] = msg.value("role", "assistant");
                ollama_resp["message"]["content"] = msg.value("content", "");
                if (msg.contains("tool_calls")) ollama_resp["message"]["tool_calls"] = msg["tool_calls"];
                ollama_resp["done"] = true;
            }
            res.set_content(ollama_resp.dump(), "application/json");
        } else {
            res.status = resp ? resp->status : 500;
            res.set_content(R"({"error":"DeepSeek API failed"})", "application/json");
        }
    } catch (const std::exception& e) {
        res.status = 400;
        res.set_content(R"({"error":")" + std::string(e.what()) + R"("})", "application/json");
    }
}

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

void HandleTags(const httplib::Request&, httplib::Response& res) {
    json tags = {
        {"models", {
            {{"name", "deepseek-v4-flash"}, {"modified_at", "2025-01-01T00:00:00Z"}, {"size", 0}, {"capabilities", {{"tools", true}}}},
            {{"name", "deepseek-v4-pro"}, {"modified_at", "2025-01-01T00:00:00Z"}, {"size", 0}, {"capabilities", {{"tools", true}}}}
        }}
    };
    res.set_content(tags.dump(), "application/json");
}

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

void RunHttpServer() {
    auto server = std::make_unique<httplib::Server>();

    server->Get("/test", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("DeepSeek Bridge is running!", "text/plain");
    });

    server->Post("/v1/chat/completions", HandleOpenAICompletions);
    server->Get("/v1/models", HandleV1Models);
    server->Post("/api/chat", HandleOllamaChat);
    server->Get("/api/tags", HandleTags);
    server->Post("/api/show", HandleShow);
    server->Get("/", [](const httplib::Request&, httplib::Response& res) {
        res.set_content("DeepSeek Bridge v2.0 (V4 models)", "text/plain");
    });

    Log("Bridge listening on port " + std::to_string(BRIDGE_PORT));
    server->listen("127.0.0.1", BRIDGE_PORT);
    Log("Server stopped.");
}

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
                L"DeepSeek V4 Bridge\n"
                L"模型: deepseek-v4-flash, deepseek-v4-pro\n"
                L"支持: Tool Calls, JSON Output, Reasoning\n"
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

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow) {
    if (std::string(DEEPSEEK_API_KEY) == "sk-你的新API密钥") {
        MessageBoxW(NULL, L"请在代码最上方修改 DEEPSEEK_API_KEY 宏定义！", L"配置错误", MB_OK | MB_ICONERROR);
        return 1;
    }

    MessageBoxW(NULL, L"DeepSeek Bridge 正在启动...\n监听端口 11434", L"启动", MB_OK);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(WNDCLASSEXW);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = L"DeepSeekBridgeClass";
    if (!RegisterClassExW(&wc)) {
        MessageBoxW(NULL, L"窗口类注册失败", L"错误", MB_OK | MB_ICONERROR);
        return 1;
    }

    HWND hWnd = CreateWindowExW(0, wc.lpszClassName, L"DeepSeek Bridge",
                                WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                400, 200, NULL, NULL, hInstance, NULL);
    if (!hWnd) {
        MessageBoxW(NULL, L"窗口创建失败", L"错误", MB_OK | MB_ICONERROR);
        return 1;
    }

    std::thread(RunHttpServer).detach();

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shlwapi.h>
#include <filesystem>
#include <string>
#include <cstdio>

#include "WebView2.h"
#include "WebView2Helper.h"
#include "FileManager.h"
#include "FileDialogs.h"

//编码转换
std::string WideToUtf8(const std::wstring& text)
{
    if(text.empty())
        return {};

    int size = WideCharToMultiByte(
        CP_UTF8, 0, text.c_str(),
        static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    if (size <= 0)
        return {};
    
    std::string out(static_cast<size_t>(size), '\0');
    WideCharToMultiByte(
        CP_UTF8, 0, text.c_str(), static_cast<int>
        (text.size()), out.data(), size, nullptr, nullptr
    );
    return out;
}

std::wstring Utf8ToWide(const std::string& text)
{
    if (text.empty())
        return {};
    
    int size = MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>
        (text.size()), nullptr, 0
    );
    if (size <= 0)
        return {};
    
    std::wstring out(static_cast<size_t>(size), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, text.data(), static_cast<int>
        (text.size()), out.data(), size        
    );
    return out;
}

//JSON转义 + 发消息
std::string JsonEscape(const std::string& input)
{
    std::string out;
    out.reserve(input.size() + 16);

    for (unsigned char c : input)
    {
        switch (c) 
        {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20)
                {
                    char buffer[8] = {};
                    std::snprintf(buffer, sizeof(buffer), "\\u%04x", c);
                    out += buffer;
                }
                else
                {
                    out += static_cast<char>(c);
                }
        }
    }
    return out;
}

void PostJson(ICoreWebView2* webview, const std::string& json)
{
    if (!webview)
        return;
    std::wstring wide = Utf8ToWide(json);
    webview->PostWebMessageAsString(wide.c_str());
}

std::string FileFieldsJson(const std::filesystem::path& path)
{
    return "\"path\":\"" + JsonEscape(WideToUtf8(path.wstring())) + "\","
        "\"name\":\"" + JsonEscape(WideToUtf8(path.filename().wstring())) + "\"";
}

// WebView2 全局控制接口指针
static ICoreWebView2Controller* g_controller = nullptr;
static ICoreWebView2* g_webview = nullptr;
//文件路径
static std::filesystem::path g_currentFilePath;
// 文件选择框打开期间置 true，防止重复弹框
static bool g_dialogOpen = false;

// 获取当前运行目录下的本地 HTML 绝对路径
std::wstring GetLocalAssetUrl(const std::wstring& relativePath) {
    wchar_t exePath[MAX_PATH] = { 0 };
    GetModuleFileNameW(NULL, exePath, MAX_PATH);
    PathRemoveFileSpecW(exePath);

    std::wstring fullPath = exePath;
    fullPath += L"\\" + relativePath;

    // 转换为标准 file:/// 协议 URL
    constexpr DWORD MAX_URL = 2048;
    wchar_t fileUrl[MAX_URL] = { 0 };
    DWORD urlLen = MAX_URL;
    UrlCreateFromPathW(fullPath.c_str(), fileUrl, &urlLen, 0);

    return fileUrl;
}

//打开文件
void HandleOpenCommand(
    HWND hWnd, 
    ICoreWebView2* webview
    )
{
    if (g_dialogOpen)
        return;

    std::filesystem::path picked;
    bool canceled = false;

    g_dialogOpen = true;
    bool selected = ShowOpenMarkdownDialog(hWnd, picked, canceled);
    g_dialogOpen = false;

    if (canceled) {
        return;
    }

    if (!selected || picked.empty())
    {
        PostJson(webview, "{\"type\":\"open-failed\",\"message\":\"打开文件选择框失败\"}");
        return;
    }

    std::string content;
    if (!readFile(picked, content))
    {
        PostJson(webview, "{\"type\":\"open-failed\",\"message\":\"读取文件失败\"}");
        return;
    }

    g_currentFilePath = picked;

    std::string json = "{\"type\":\"opened\","+ FileFieldsJson(picked) + ",\"content\":\"" + JsonEscape(content) + "\"}";
    PostJson(webview, json);
}

//保存文件
void HandleSaveCommand(
    HWND hWnd,
    ICoreWebView2* webview,
    const std::string& content,
    bool forceChooseLocation
    )
{

    if (g_dialogOpen)
    return;

    std::filesystem::path target = g_currentFilePath;

    if(target.empty() || forceChooseLocation)
    {
        std::wstring defaultName = target.empty() ? L"未命名.md" : target.filename().wstring();
        std::filesystem::path picked;
        bool canceled = false;

        g_dialogOpen = true;
        bool selected = ShowSaveMarkdownDialog(hWnd, defaultName, picked, canceled);
        g_dialogOpen = false;

        if (canceled)
        {
            PostJson(webview, "{\"type\":\"save-canceled\"}");
            return;
        }

        if (!selected || picked.empty())
        {
            PostJson(webview, "{\"type\":\"save-failed\",\"message\":\"保存文件选择框失败\"}");
            return;
        }

        target = picked;    
    }

    if(!saveFile(target, content))
    {
        PostJson(webview, "{\"type\":\"save-failed\",\"message\":\"写入文件失败\"}");
        return;
    }

    g_currentFilePath = target;

    std::string json = "{\"type\":\"saved\","+ FileFieldsJson(target) + "}";
    PostJson(webview, json);
}

// 初始化 WebView2 运行时并绑定到指定的窗口 HWND
void InitWebView(HWND hWnd) {
    // 步骤 1：异步创建 WebView2 环境
    auto onEnvCreated = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
        [hWnd](HRESULT result, ICoreWebView2Environment* env) -> HRESULT {
            if (FAILED(result) || !env) {
                MessageBoxW(hWnd, L"创建 WebView2 环境失败！请检查系统是否安装了 WebView2 Runtime。", L"错误", MB_ICONERROR);
                return result;
            }

            // 步骤 2：环境创建成功后，异步创建 Controller（关联到宿主窗口句柄）
            auto onControllerCreated = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
                [hWnd](HRESULT res, ICoreWebView2Controller* controller) -> HRESULT {
                    if (FAILED(res) || !controller) {
                        MessageBoxW(hWnd, L"创建 WebView2 Controller 失败！", L"错误", MB_ICONERROR);
                        return res;
                    }

                    g_controller = controller;
                    g_controller->AddRef(); // 增加引用计数持有指针
                    g_controller->get_CoreWebView2(&g_webview);
                    //修改中
                    auto onMessageReceived = Callback<ICoreWebView2WebMessageReceivedEventHandler>(
                        [hWnd](ICoreWebView2* sender, ICoreWebView2WebMessageReceivedEventArgs* args) -> HRESULT {
                            LPWSTR message = nullptr;
                            HRESULT hr = args->TryGetWebMessageAsString(&message);
                            if (FAILED(hr) || !message) 
                            {
                                if (message) CoTaskMemFree(message);
                                return FAILED(hr) ? hr : E_FAIL;
                            }

                            std::string raw = WideToUtf8(std::wstring(message));
                            CoTaskMemFree(message);

                            std::string type = raw;
                            std::string payload;
                            size_t separator = raw.find("|");
                            if (separator != std::string::npos)
                            {
                                type = raw.substr(0, separator);
                                payload = raw.substr(separator + 1);
                            }

                            if (type == "open")
                            {
                                HandleOpenCommand(hWnd, sender);
                            }
                            else if (type == "save")
                            {
                                HandleSaveCommand(hWnd, sender, payload, false);
                            }
                            else if (type == "save-as")
                            {
                                HandleSaveCommand(hWnd, sender, payload, true);
                            }
                            else if (type == "new")
                            {
                                g_currentFilePath.clear();
                                PostJson(sender, "{\"type\":\"new-document\"}");
                            }
                            else if (type == "exit")
                            {
                                PostQuitMessage(0);
                                // PostQuitMessage(hWnd, WM_CLOSE, 0, 0);
                            }
                            else
                            {
                                PostJson(sender, "{\"type\":\"error\",\"message\":\"未知的消息类型: " + JsonEscape(type) + "\"}");
                            }

                            return S_OK;
                        }
                    );

                    EventRegistrationToken messageToken{};
                    HRESULT messageHandlerResult = g_webview->add_WebMessageReceived(
                        onMessageReceived, &messageToken);
                    if (FAILED(messageHandlerResult)) {
                        MessageBoxW(hWnd, L"注册保存消息处理程序失败！", L"错误", MB_ICONERROR);
                        return messageHandlerResult;
                    }

                    // 调整 WebView2 区域使其贴合窗口客户区
                    RECT bounds;
                    GetClientRect(hWnd, &bounds);
                    g_controller->put_Bounds(bounds);

                    // 步骤 3：加载本地前端页面
                    std::wstring startUrl = GetLocalAssetUrl(L"assets\\index.html");
                    g_webview->Navigate(startUrl.c_str());
                    g_webview->add_PermissionRequested(
                        Callback<ICoreWebView2PermissionRequestedEventHandler>(
                            [](ICoreWebView2*, ICoreWebView2PermissionRequestedEventArgs* args) -> HRESULT {
                                COREWEBVIEW2_PERMISSION_KIND kind;
                                if (SUCCEEDED(args->get_PermissionKind(&kind))
                                    && kind == COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ) {
                                    args->put_State(COREWEBVIEW2_PERMISSION_STATE_ALLOW);
                                }
                                return S_OK;
                            }
                        ),
                        nullptr
                    );
                    return S_OK;
                }
            );

            env->CreateCoreWebView2Controller(hWnd, onControllerCreated);
            return S_OK;
        }
    );

    // 调用官方加载器接口启动初始化流程
    CreateCoreWebView2EnvironmentWithOptions(nullptr, nullptr, nullptr, onEnvCreated);
}

// 窗口消息处理过程
LRESULT CALLBACK WndProc(HWND hWnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
    case WM_SIZE:
        // 当宿主窗口大小发生改变时，同步更新 WebView2 的尺寸
        if (g_controller != nullptr) {
            RECT bounds;
            GetClientRect(hWnd, &bounds);
            g_controller->put_Bounds(bounds);
        }
        return 0;

    case WM_DESTROY:
        // 释放 WebView2 接口对象
        if (g_webview) {
            g_webview->Release();
            g_webview = nullptr;
        }
        if (g_controller) {
            g_controller->Close();
            g_controller->Release();
            g_controller = nullptr;
        }
        PostQuitMessage(0);
        return 0;

    default:
        return DefWindowProcW(hWnd, message, wParam, lParam);
    }
}

// 应用程序入口点 (Win32 GUI)
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR, int nCmdShow) {
    // 初始化 COM 库（WebView2 必须要求）
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        MessageBoxW(NULL, L"COM 库初始化失败！", L"错误", MB_ICONERROR);
        return 1;
    }

    // 1. 注册窗口类
    const wchar_t CLASS_NAME[] = L"M_MEdit_MainWindow";
    WNDCLASSEXW wcex = { sizeof(WNDCLASSEXW) };
    wcex.style = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc = WndProc;
    wcex.hInstance = hInstance;
    wcex.hCursor = LoadCursor(NULL, IDC_ARROW);
    wcex.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wcex.lpszClassName = CLASS_NAME;
    RegisterClassExW(&wcex);

    // 2. 创建主窗口 (初始尺寸 1000x700，居中显示)
    HWND hWnd = CreateWindowExW(
        0, CLASS_NAME, L"M_MEdit - Markdown 编辑器",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT, CW_USEDEFAULT, 1000, 700,
        NULL, NULL, hInstance, NULL
    );

    if (!hWnd) {
        CoUninitialize();
        return 1;
    }

    ShowWindow(hWnd, nCmdShow);
    UpdateWindow(hWnd);

    // 3. 启动 WebView2
    InitWebView(hWnd);

    // 4. 标准 Windows 消息循环
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // 反初始化 COM
    CoUninitialize();
    return (int)msg.wParam;
}

// 兼容 ANSI 链接器入口
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPSTR, int nCmdShow) {
    return wWinMain(hInstance, hPrevInstance, GetCommandLineW(), nCmdShow);
}

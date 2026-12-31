#include "provider.h"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <wincred.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <future>
#include <initializer_list>
#include <thread>
#include <utility>

namespace {
constexpr wchar_t ClassName[] = L"TheWritingApp.Rephrase";
constexpr wchar_t Preferences[] = L"Software\\TheWritingApp\\Rephrase";
constexpr UINT_PTR RequestTimer = 1;
constexpr UINT CopySelected = WM_APP + 1;
constexpr int SingleLineEditorHeight = 34;
constexpr int MaxEditorHeight = 150;

enum ControlId {
    Editor = 100, Rewrite, Settings, Results,
    ProviderChoice, CountChoice, OpenAiKey, ClaudeKey, RemoveOpenAi, RemoveClaude,
    FirstTone,
};

constexpr const wchar_t* ToneLabels[] = {L"Natural", L"Formal", L"Casual", L"Academic", L"Concise", L"Friendly"};
constexpr int ToneCount = sizeof(ToneLabels) / sizeof(ToneLabels[0]);

struct App {
    HWND window{}, editor{}, rewrite{}, settings{}, sourceLabel{};
    HWND toneButtons[ToneCount]{};
    HWND results{}, resultsLabel{}, status{};
    HFONT font{}, heading{};
    UINT dpi{};
    int provider{}, count{}, tone{};
    int editorHeight{SingleLineEditorHeight}, editorLineHeight{17};
    std::vector<std::wstring> rewrites;
    std::future<RewriteResponse> pending;

    int px(int value) const { return MulDiv(value, dpi, 96); }
};

struct SettingsDialog {
    App& app;
    HWND provider{}, count{}, keys[2]{}, status{};
};

const wchar_t* ProviderName(int provider) { return provider == 0 ? L"OpenAI" : L"Claude"; }

int ReadPreference(const wchar_t* name, int fallback, int low, int high) {
    DWORD value = 0;
    DWORD size = sizeof(value);
    if (RegGetValueW(HKEY_CURRENT_USER, Preferences, name, RRF_RT_REG_DWORD, nullptr, &value, &size) != ERROR_SUCCESS ||
        value < static_cast<DWORD>(low) || value > static_cast<DWORD>(high)) return fallback;
    return static_cast<int>(value);
}

bool SavePreference(const wchar_t* name, int value) {
    const DWORD data = static_cast<DWORD>(value);
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, Preferences, 0, nullptr, REG_OPTION_NON_VOLATILE,
            KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) return false;
    const LSTATUS status = RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&data), sizeof(data));
    RegCloseKey(key);
    return status == ERROR_SUCCESS;
}

std::wstring ReadText(HWND control) {
    const int size = GetWindowTextLengthW(control);
    std::wstring text(static_cast<size_t>(size) + 1, L'\0');
    text.resize(GetWindowTextW(control, text.data(), size + 1));
    return text;
}

std::wstring Trim(std::wstring text) {
    auto meaningful = [](wchar_t value) { return !std::iswspace(value); };
    const auto first = std::find_if(text.begin(), text.end(), meaningful);
    if (first == text.end()) return {};
    return std::wstring(first, std::find_if(text.rbegin(), text.rend(), meaningful).base());
}

HWND Control(HWND parent, HFONT font, const wchar_t* kind, const wchar_t* title, DWORD style,
             int id = 0, DWORD extended = 0) {
    HWND child = CreateWindowExW(extended, kind, title, WS_CHILD | WS_VISIBLE | style,
        0, 0, 0, 0, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
    return child;
}

void Place(const App& app, HWND child, int x, int y, int width, int height) {
    MoveWindow(child, app.px(x), app.px(y), app.px(width), app.px(height), TRUE);
}

void AddChoices(HWND combo, std::initializer_list<const wchar_t*> items, int selected) {
    for (const auto item : items) SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item));
    SendMessageW(combo, CB_SETCURSEL, selected, 0);
}

void SetStatus(App& app, const std::wstring& message) {
    SetWindowTextW(app.status, message.c_str());
}

void ReadyStatus(App& app) {
    SetStatus(app, std::wstring(ProviderName(app.provider)) + L" · " + std::to_wstring(app.count) +
        (app.count == 1 ? L" rewrite" : L" rewrites"));
}

RECT ResultTextRect(const App& app, RECT row) {
    row.left += app.px(11);
    row.right -= app.px(11);
    row.top += app.px(7);
    row.bottom -= app.px(7);
    return row;
}

void SizeResults(App& app) {
    if (app.rewrites.empty()) return;
    RECT client{};
    GetClientRect(app.results, &client);
    HDC dc = GetDC(app.results);
    if (!dc) return;
    HGDIOBJ previous = SelectObject(dc, app.font);
    for (size_t index = 0; index < app.rewrites.size(); ++index) {
        RECT textBounds = ResultTextRect(app, client);
        DrawTextW(dc, app.rewrites[index].c_str(), -1, &textBounds, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
        const auto height = std::clamp<LONG>(textBounds.bottom - textBounds.top + app.px(14), app.px(38), 255);
        SendMessageW(app.results, LB_SETITEMHEIGHT, index, height);
    }
    SelectObject(dc, previous);
    ReleaseDC(app.results, dc);
}

void PresentResults(App& app, std::vector<std::wstring> values) {
    SendMessageW(app.results, LB_RESETCONTENT, 0, 0);
    app.rewrites = std::move(values);
    for (const auto& value : app.rewrites) {
        SendMessageW(app.results, LB_ADDSTRING, 0, reinterpret_cast<LPARAM>(value.c_str()));
    }
    SizeResults(app);
    SendMessageW(app.results, LB_SETTOPINDEX, 0, 0);
}

void UpdateRewriteButton(App& app) {
    EnableWindow(app.rewrite, !app.pending.valid() && !Trim(ReadText(app.editor)).empty());
}

bool CopyText(HWND owner, const std::wstring& text) {
    const size_t size = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL buffer = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!buffer) return false;
    void* memory = GlobalLock(buffer);
    if (!memory) {
        GlobalFree(buffer);
        return false;
    }
    std::memcpy(memory, text.c_str(), size);
    GlobalUnlock(buffer);
    if (!OpenClipboard(owner)) {
        GlobalFree(buffer);
        return false;
    }
    const bool copied = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, buffer);
    CloseClipboard();
    if (!copied) GlobalFree(buffer);
    return copied;
}

LRESULT CALLBACK ResultsProcedure(HWND list, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
    if (message == WM_GETDLGCODE && w == VK_RETURN) return DLGC_WANTMESSAGE;
    if (message == WM_KEYDOWN && w == VK_RETURN) {
        const auto index = SendMessageW(list, LB_GETCURSEL, 0, 0);
        if (index != LB_ERR) SendMessageW(GetParent(list), CopySelected, index, 0);
        return 0;
    }
    if (message == WM_LBUTTONUP) {
        const LRESULT result = DefSubclassProc(list, message, w, l);
        const auto item = SendMessageW(list, LB_ITEMFROMPOINT, 0, l);
        const auto index = LOWORD(item);
        RECT box{};
        POINT point{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (!HIWORD(item) && SendMessageW(list, LB_GETITEMRECT, index, reinterpret_cast<LPARAM>(&box)) != LB_ERR &&
            PtInRect(&box, point)) {
            SendMessageW(GetParent(list), CopySelected, index, 0);
        }
        return result;
    }
    return DefSubclassProc(list, message, w, l);
}

void StartRewrite(App& app) {
    if (app.pending.valid()) return;
    const auto sentence = Trim(ReadText(app.editor));
    if (sentence.empty()) return;
    const int provider = app.provider;
    const int count = app.count;
    std::string body = BuildRequest(provider, app.tone, count, sentence);
    if (body.empty()) {
        SetStatus(app, L"Use plain text up to 16,000 UTF-8 bytes.");
        return;
    }
    bool failed = false;
    auto key = ReadApiKey(provider, failed);
    if (key.empty()) {
        SetStatus(app, failed ? L"Rephrase couldn’t read your API key from Credential Manager." :
            std::wstring(L"Add your ") + ProviderName(provider) + L" API key in Settings.");
        return;
    }

    if (!SetTimer(app.window, RequestTimer, 100, nullptr)) {
        SetStatus(app, L"Couldn’t start the request. Try again.");
        return;
    }
    try {
        std::promise<RewriteResponse> completion;
        app.pending = completion.get_future();
        std::thread([completion = std::move(completion), body = std::move(body),
                     key = std::move(key), provider, count]() mutable {
            try {
                completion.set_value(FetchRewrites(provider, count, body, key));
            } catch (...) {
                completion.set_value({{}, L"Couldn’t complete the request. Try again."});
            }
        }).detach();
    } catch (...) {
        KillTimer(app.window, RequestTimer);
        app.pending = {};
        SetStatus(app, L"Couldn’t start the request. Try again.");
        return;
    }
    PresentResults(app, {});
    UpdateRewriteButton(app);
    SetStatus(app, std::wstring(L"Rephrasing with ") + ProviderName(provider) + L"…");
}

void CheckCompletion(App& app) {
    if (!app.pending.valid() || app.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
    KillTimer(app.window, RequestTimer);
    auto response = app.pending.get();
    PresentResults(app, std::move(response.rewrites));
    SetStatus(app, response.error.empty() ? L"Click a rewrite to copy it." : response.error);
    UpdateRewriteButton(app);
}

void RefreshKeyBox(SettingsDialog& dialog, int provider) {
    bool failed = false;
    const bool saved = !ReadApiKey(provider, failed).empty();
    SetWindowTextW(dialog.keys[provider], L"");
    SendMessageW(dialog.keys[provider], EM_SETCUEBANNER, FALSE,
        reinterpret_cast<LPARAM>(saved ? L"Saved · enter to replace" : L"Enter API key"));
}

bool SaveSettings(SettingsDialog& dialog) {
    std::wstring keys[] = {Trim(ReadText(dialog.keys[0])), Trim(ReadText(dialog.keys[1]))};
    for (const auto& key : keys) {
        if (key.size() > CRED_MAX_CREDENTIAL_BLOB_SIZE / sizeof(wchar_t) ||
            !std::all_of(key.begin(), key.end(), [](wchar_t c) { return c >= 33 && c <= 126; })) {
            SetWindowTextW(dialog.status, L"Use an API key up to 1,280 characters without spaces or line breaks.");
            return false;
        }
    }
    for (int index = 0; index < 2; ++index) {
        if (keys[index].empty()) continue;
        if (!WriteApiKey(index, keys[index])) {
            SetWindowTextW(dialog.status, L"Credential Manager couldn’t save the API key.");
            return false;
        }
        RefreshKeyBox(dialog, index);
    }
    const int provider = static_cast<int>(SendMessageW(dialog.provider, CB_GETCURSEL, 0, 0));
    const int count = static_cast<int>(SendMessageW(dialog.count, CB_GETCURSEL, 0, 0)) + 1;
    if (!SavePreference(L"Provider", provider) || !SavePreference(L"VariationCount", count)) {
        SetWindowTextW(dialog.status, L"Windows couldn’t save your preferences.");
        return false;
    }
    dialog.app.provider = provider;
    dialog.app.count = count;
    return true;
}

INT_PTR CALLBACK SettingsProcedure(HWND window, UINT message, WPARAM w, LPARAM l) {
    auto* dialog = reinterpret_cast<SettingsDialog*>(GetWindowLongPtrW(window, DWLP_USER));
    if (message == WM_INITDIALOG) {
        dialog = reinterpret_cast<SettingsDialog*>(l);
        SetWindowLongPtrW(window, DWLP_USER, l);
        auto& app = dialog->app;
        SetWindowTextW(window, L"Settings");
        RECT bounds{0, 0, app.px(490), app.px(270)};
        AdjustWindowRectEx(&bounds, static_cast<DWORD>(GetWindowLongPtrW(window, GWL_STYLE)), FALSE, 0);
        RECT owner{};
        GetWindowRect(app.window, &owner);
        const int width = bounds.right - bounds.left;
        const int height = bounds.bottom - bounds.top;
        SetWindowPos(window, nullptr, (owner.left + owner.right - width) / 2,
            (owner.top + owner.bottom - height) / 2, width, height, SWP_NOZORDER | SWP_NOACTIVATE);

        const auto label = [&](const wchar_t* text, int y) {
            Place(app, Control(window, app.font, L"STATIC", text, SS_LEFT), 20, y, 146, 22);
        };
        label(L"API provider", 25);
        dialog->provider = Control(window, app.font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, ProviderChoice);
        Place(app, dialog->provider, 170, 20, 299, 140);
        AddChoices(dialog->provider, {L"OpenAI", L"Claude"}, app.provider);

        label(L"Rewrites per request", 65);
        dialog->count = Control(window, app.font, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, CountChoice);
        Place(app, dialog->count, 170, 60, 299, 220);
        AddChoices(dialog->count, {L"1", L"2", L"3", L"4", L"5", L"6", L"7", L"8", L"9", L"10"}, app.count - 1);

        for (int index = 0; index < 2; ++index) {
            const int y = 100 + index * 40;
            label(index == 0 ? L"OpenAI API key" : L"Claude API key", y + 5);
            dialog->keys[index] = Control(window, app.font, L"EDIT", L"",
                WS_TABSTOP | ES_PASSWORD | ES_AUTOHSCROLL, OpenAiKey + index, WS_EX_CLIENTEDGE);
            SendMessageW(dialog->keys[index], EM_SETLIMITTEXT, CRED_MAX_CREDENTIAL_BLOB_SIZE / sizeof(wchar_t), 0);
            Place(app, dialog->keys[index], 170, y, 211, 27);
            RefreshKeyBox(*dialog, index);
            Place(app, Control(window, app.font, L"BUTTON", L"Remove",
                WS_TABSTOP | BS_PUSHBUTTON, RemoveOpenAi + index), 391, y, 78, 27);
        }
        dialog->status = Control(window, app.font, L"STATIC", L"API keys are stored in Windows Credential Manager.", SS_LEFT);
        Place(app, dialog->status, 20, 181, 450, 40);
        Place(app, Control(window, app.font, L"BUTTON", L"Cancel", WS_TABSTOP | BS_PUSHBUTTON, IDCANCEL), 301, 224, 80, 29);
        Place(app, Control(window, app.font, L"BUTTON", L"Save", WS_TABSTOP | BS_DEFPUSHBUTTON, IDOK), 391, 224, 78, 29);
        SendMessageW(window, DM_SETDEFID, IDOK, 0);
        return TRUE;
    }
    if (!dialog) return FALSE;
    if (message == WM_CLOSE) {
        EndDialog(window, IDCANCEL);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    switch (LOWORD(w)) {
        case IDOK:
            if (SaveSettings(*dialog)) EndDialog(window, IDOK);
            return TRUE;
        case IDCANCEL:
            EndDialog(window, IDCANCEL);
            return TRUE;
        case RemoveOpenAi:
        case RemoveClaude: {
            const int provider = LOWORD(w) - RemoveOpenAi;
            if (RemoveApiKey(provider)) {
                RefreshKeyBox(*dialog, provider);
                SetWindowTextW(dialog->status, L"API key removed.");
            } else {
                SetWindowTextW(dialog->status, L"Credential Manager couldn’t remove the API key.");
            }
            return TRUE;
        }
    }
    return FALSE;
}

void ShowSettings(App& app) {
    struct alignas(DWORD) EmptyDialog {
        DLGTEMPLATE header;
        WORD menu, windowClass, title;
    } layout{};
    layout.header.style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME;
    layout.header.cx = 290;
    layout.header.cy = 160;
    SettingsDialog dialog{app};
    if (DialogBoxIndirectParamW(GetModuleHandleW(nullptr), &layout.header, app.window,
            SettingsProcedure, reinterpret_cast<LPARAM>(&dialog)) == IDOK && !app.pending.valid()) {
        ReadyStatus(app);
    }
}

int MeasureEditorHeight(const App& app) {
    const int lines = std::max(1, static_cast<int>(SendMessageW(app.editor, EM_GETLINECOUNT, 0, 0)));
    return std::min(SingleLineEditorHeight + (lines - 1) * app.editorLineHeight, MaxEditorHeight);
}

void Layout(App& app) {
    RECT client{};
    GetClientRect(app.window, &client);
    const int width = MulDiv(client.right, 96, app.dpi);
    const int height = MulDiv(client.bottom, 96, app.dpi);
    Place(app, app.sourceLabel, 22, 20, width - 150, 28);
    Place(app, app.settings, width - 110, 20, 88, 28);
    Place(app, app.editor, 22, 59, width - 44, app.editorHeight);
    const int editorHeight = MeasureEditorHeight(app);
    if (app.editorHeight != editorHeight) {
        app.editorHeight = editorHeight;
        Place(app, app.editor, 22, 59, width - 44, editorHeight);
    }
    const int actionsTop = 71 + app.editorHeight;
    for (int index = 0; index < ToneCount; ++index) {
        Place(app, app.toneButtons[index], 22 + index * 65, actionsTop, 61, 30);
    }
    Place(app, app.rewrite, width - 126, actionsTop, 104, 30);
    Place(app, app.resultsLabel, 22, actionsTop + 48, width - 44, 26);
    Place(app, app.status, 22, actionsTop + 82, width - 44, 39);
    Place(app, app.results, 22, actionsTop + 124, width - 44, std::max(height - actionsTop - 146, 1));
    SizeResults(app);
}

void CreateControls(App& app) {
    NONCLIENTMETRICSW metrics{};
    metrics.cbSize = sizeof(metrics);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
        app.font = CreateFontIndirectW(&metrics.lfMessageFont);
    }
    app.heading = CreateFontW(-app.px(19), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, DEFAULT_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    auto create = [&](const wchar_t* kind, const wchar_t* title, DWORD style, int id = 0, DWORD extended = 0) {
        return Control(app.window, app.font, kind, title, style, id, extended);
    };
    app.sourceLabel = Control(app.window, app.heading, L"STATIC", L"Original", SS_LEFT);
    app.editor = create(L"EDIT", L"", WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
        Editor, WS_EX_CLIENTEDGE);
    SendMessageW(app.editor, EM_SETLIMITTEXT, 16000, 0);
    if (HDC dc = GetDC(app.editor)) {
        const auto previous = app.font ? SelectObject(dc, app.font) : nullptr;
        TEXTMETRICW textMetrics{};
        if (GetTextMetricsW(dc, &textMetrics)) {
            app.editorLineHeight = MulDiv(textMetrics.tmHeight, 96, app.dpi);
        }
        if (previous) SelectObject(dc, previous);
        ReleaseDC(app.editor, dc);
    }
    app.tone = ReadPreference(L"Tone", 0, 0, ToneCount - 1);
    for (int index = 0; index < ToneCount; ++index) {
        DWORD style = BS_AUTORADIOBUTTON | BS_PUSHLIKE;
        if (index == 0) style |= WS_GROUP;
        if (index == app.tone) style |= WS_TABSTOP;
        app.toneButtons[index] = create(L"BUTTON", ToneLabels[index], style, FirstTone + index);
    }
    CheckRadioButton(app.window, FirstTone, FirstTone + ToneCount - 1, FirstTone + app.tone);
    app.rewrite = create(L"BUTTON", L"Rephrase", WS_GROUP | WS_TABSTOP | BS_PUSHBUTTON, Rewrite);
    app.settings = create(L"BUTTON", L"Settings…", WS_TABSTOP | BS_PUSHBUTTON, Settings);
    app.resultsLabel = Control(app.window, app.heading, L"STATIC", L"Rewrites", SS_LEFT);
    app.status = create(L"STATIC", L"", SS_LEFT);
    app.results = create(L"LISTBOX", L"", WS_TABSTOP | WS_VSCROLL | LBS_NOTIFY | LBS_OWNERDRAWVARIABLE |
        LBS_HASSTRINGS | LBS_NOINTEGRALHEIGHT, Results, WS_EX_CLIENTEDGE);
    SetWindowSubclass(app.results, ResultsProcedure, 1, 0);
    UpdateRewriteButton(app);
    ReadyStatus(app);
}

LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM w, LPARAM l) {
    auto* app = reinterpret_cast<App*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        app = static_cast<App*>(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
        app->window = window;
        SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
    }
    if (!app) return DefWindowProcW(window, message, w, l);
    switch (message) {
        case WM_CREATE:
            CreateControls(*app);
            Layout(*app);
            return 0;
        case WM_GETMINMAXINFO:
            reinterpret_cast<MINMAXINFO*>(l)->ptMinTrackSize = {app->px(580), app->px(460)};
            return 0;
        case WM_SIZE:
            Layout(*app);
            return 0;
        case WM_COMMAND:
            if (LOWORD(w) == Rewrite && (HIWORD(w) == BN_CLICKED || HIWORD(w) == 1)) StartRewrite(*app);
            if (LOWORD(w) == Settings && HIWORD(w) == BN_CLICKED) ShowSettings(*app);
            if (LOWORD(w) == Editor && HIWORD(w) == EN_CHANGE) {
                UpdateRewriteButton(*app);
                if (MeasureEditorHeight(*app) != app->editorHeight) {
                    Layout(*app);
                    SendMessageW(app->editor, EM_SCROLLCARET, 0, 0);
                }
            }
            if (LOWORD(w) >= FirstTone && LOWORD(w) < FirstTone + ToneCount && HIWORD(w) == BN_CLICKED) {
                app->tone = LOWORD(w) - FirstTone;
                SavePreference(L"Tone", app->tone);
            }
            return 0;
        case WM_TIMER:
            if (w == RequestTimer) CheckCompletion(*app);
            return 0;
        case CopySelected:
            if (w < app->rewrites.size()) {
                const bool copied = CopyText(window, app->rewrites[w]);
                SetStatus(*app, copied ? L"Copied to clipboard." : L"Couldn’t copy to the clipboard.");
            }
            return 0;
        case WM_MEASUREITEM:
            if (w == Results) {
                reinterpret_cast<MEASUREITEMSTRUCT*>(l)->itemHeight = app->px(38);
                return TRUE;
            }
            break;
        case WM_DRAWITEM:
            if (w == Results) {
                const auto& draw = *reinterpret_cast<DRAWITEMSTRUCT*>(l);
                const bool selected = (draw.itemState & ODS_SELECTED) != 0;
                FillRect(draw.hDC, &draw.rcItem, GetSysColorBrush(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW));
                if (draw.itemID < app->rewrites.size()) {
                    RECT text = ResultTextRect(*app, draw.rcItem);
                    SetBkMode(draw.hDC, TRANSPARENT);
                    SetTextColor(draw.hDC, GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT));
                    const HGDIOBJ previous = SelectObject(draw.hDC, app->font);
                    DrawTextW(draw.hDC, app->rewrites[draw.itemID].c_str(), -1, &text, DT_WORDBREAK | DT_NOPREFIX | DT_END_ELLIPSIS);
                    SelectObject(draw.hDC, previous);
                }
                if (draw.itemState & ODS_FOCUS) DrawFocusRect(draw.hDC, &draw.rcItem);
                return TRUE;
            }
            break;
        case WM_DESTROY:
            if (app->font) DeleteObject(app->font);
            if (app->heading) DeleteObject(app->heading);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(window, message, w, l);
}
}

extern "C" int rephrase_native_check() { return CheckWindowsProvider(); }

extern "C" int rephrase_run() {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_SYSTEM_AWARE);
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    App app{};
    app.dpi = GetDpiForSystem();
    app.provider = ReadPreference(L"Provider", 0, 0, 1);
    app.count = ReadPreference(L"VariationCount", 4, 1, 10);
    const auto instance = GetModuleHandleW(nullptr);
    WNDCLASSW type{};
    type.lpfnWndProc = WindowProcedure;
    type.hInstance = instance;
    type.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    type.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    type.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    type.lpszClassName = ClassName;
    if (!RegisterClassW(&type)) return 1;
    HWND window = CreateWindowExW(WS_EX_CONTROLPARENT, ClassName, L"Rephrase", WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, app.px(670), app.px(590), nullptr, nullptr, instance, &app);
    if (!window) return 1;
    ShowWindow(window, SW_SHOW);
    SetFocus(app.editor);

    ACCEL shortcut{FVIRTKEY | FCONTROL, VK_RETURN, Rewrite};
    HACCEL accelerators = CreateAcceleratorTableW(&shortcut, 1);
    MSG message{};
    BOOL result;
    while ((result = GetMessageW(&message, nullptr, 0, 0)) > 0) {
        if (!TranslateAcceleratorW(window, accelerators, &message) && !IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (accelerators) DestroyAcceleratorTable(accelerators);
    return result == -1 ? 1 : static_cast<int>(message.wParam);
}

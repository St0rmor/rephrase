#include "provider.h"

#include <windows.h>
#include <wincred.h>
#include <winhttp.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string_view>
#include <utility>

extern "C" char* rephrase_request(int provider, int tone, int count, const char* sentence);
extern "C" void rephrase_free_request(char* request);
extern "C" const char* rephrase_limit_message(int provider, int status, const char* code, const char* type);

namespace {
using winrt::Windows::Data::Json::JsonArray;
using winrt::Windows::Data::Json::JsonObject;
using InternetHandle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

struct Apartment {
    Apartment() { winrt::init_apartment(); }
    ~Apartment() { winrt::uninit_apartment(); }
    Apartment(const Apartment&) = delete;
    Apartment& operator=(const Apartment&) = delete;
};

struct Provider {
    const wchar_t* name;
    const wchar_t* host;
    const wchar_t* path;
    const wchar_t* credential;
};

constexpr Provider Providers[] = {
    {L"OpenAI", L"api.openai.com", L"/v1/responses", L"TheWritingApp/Rephrase/OpenAI"},
    {L"Claude", L"api.anthropic.com", L"/v1/messages", L"TheWritingApp/Rephrase/Claude"},
};

std::wstring FromUtf8(std::string_view text) {
    if (text.empty()) return {};
    const auto length = static_cast<int>(text.size());
    const int size = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, nullptr, 0);
    if (!size) return {};
    std::wstring result(size, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), length, result.data(), size);
    return result;
}

std::vector<std::wstring> ParseRewrites(int provider, int count, const std::string& body) {
    JsonObject response = JsonObject::Parse(winrt::hstring(FromUtf8(body)));
    std::wstring json;
    if (provider == 0) {
        if (response.GetNamedString(L"status", L"") != L"completed") return {};
        for (const auto item : response.GetNamedArray(L"output")) {
            auto message = item.GetObject();
            if (message.GetNamedString(L"type", L"") != L"message") continue;
            for (const auto entry : message.GetNamedArray(L"content")) {
                auto block = entry.GetObject();
                if (block.GetNamedString(L"type", L"") == L"output_text") {
                    json.append(std::wstring_view(block.GetNamedString(L"text")));
                }
            }
        }
    } else {
        if (response.GetNamedString(L"stop_reason", L"") != L"end_turn") return {};
        for (const auto entry : response.GetNamedArray(L"content")) {
            auto block = entry.GetObject();
            if (block.GetNamedString(L"type", L"") == L"text") {
                json.append(std::wstring_view(block.GetNamedString(L"text")));
            }
        }
    }

    JsonArray rewrites = JsonObject::Parse(winrt::hstring(json)).GetNamedArray(L"rewrites");
    if (rewrites.Size() != static_cast<uint32_t>(count)) return {};
    std::vector<std::wstring> values;
    for (const auto item : rewrites) {
        std::wstring value(item.GetString());
        const size_t first = value.find_first_not_of(L" \t\r\n");
        if (first == std::wstring::npos) return {};
        value = value.substr(first, value.find_last_not_of(L" \t\r\n") - first + 1);
        const auto duplicate = std::find_if(values.begin(), values.end(), [&](const auto& existing) {
            return CompareStringOrdinal(value.c_str(), -1, existing.c_str(), -1, TRUE) == CSTR_EQUAL;
        });
        if (duplicate != values.end()) return {};
        values.push_back(std::move(value));
    }
    return values;
}

RewriteResponse TransportError(const Provider& provider) {
    if (GetLastError() == ERROR_WINHTTP_TIMEOUT) return {{}, L"The request timed out. Try again."};
    return {{}, std::wstring(L"Couldn’t reach ") + provider.name + L". Check your connection and try again."};
}

RewriteResponse HttpError(int index, DWORD status, const std::string& body = {}) {
    const auto& provider = Providers[index];
    std::wstring name(provider.name);
    if (status == 401 || status == 403) return {{}, name + L" denied access. Check your API key and permissions in Settings."};
    if (status == 402 || status == 429) {
        std::string code, type;
        if (!body.empty()) {
            try {
                const Apartment apartment;
                const auto detail = JsonObject::Parse(winrt::hstring(FromUtf8(body))).GetNamedObject(L"error");
                const auto field = [&](const wchar_t* key) -> std::string {
                    const auto value = detail.Lookup(key);
                    using winrt::Windows::Data::Json::JsonValueType;
                    return value.ValueType() == JsonValueType::String ? winrt::to_string(value.GetString()) : std::string{};
                };
                if (detail.HasKey(L"code")) code = field(L"code");
                if (detail.HasKey(L"type")) type = field(L"type");
            } catch (const winrt::hresult_error&) {
                // Fall back to the status when there is no usable error object.
            }
        }
        if (const char* message = rephrase_limit_message(index, static_cast<int>(status), code.c_str(), type.c_str())) {
            return {{}, FromUtf8(message)};
        }
    }
    return {{}, name + L" returned an error (HTTP " + std::to_wstring(status) + L")."};
}
}

std::string BuildRequest(int provider, int tone, int count, const std::wstring& sentence) {
    if (sentence.empty() || sentence.size() > 16'000 || sentence.find(L'\0') != std::wstring::npos) return {};
    const auto length = static_cast<int>(sentence.size());
    const int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, sentence.data(), length, nullptr, 0, nullptr, nullptr);
    if (!size) return {};
    std::string utf8(size, '\0');
    WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, sentence.data(), length, utf8.data(), size, nullptr, nullptr);
    std::unique_ptr<char, decltype(&rephrase_free_request)> request(
        rephrase_request(provider, tone, count, utf8.c_str()), rephrase_free_request);
    return request ? std::string(request.get()) : std::string{};
}

RewriteResponse FetchRewrites(int index, int count, const std::string& body, const std::wstring& key) {
    const auto& provider = Providers[index];
    InternetHandle session(WinHttpOpen(L"Rephrase/0.1", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0), WinHttpCloseHandle);
    if (!session || !WinHttpSetTimeouts(session.get(), 15000, 15000, 15000, 45000)) return TransportError(provider);
    InternetHandle host(WinHttpConnect(session.get(), provider.host, INTERNET_DEFAULT_HTTPS_PORT, 0), WinHttpCloseHandle);
    if (!host) return TransportError(provider);
    InternetHandle request(WinHttpOpenRequest(host.get(), L"POST", provider.path, nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE), WinHttpCloseHandle);
    if (!request) return TransportError(provider);

    DWORD redirectPolicy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
    if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &redirectPolicy, sizeof(redirectPolicy))) {
        return TransportError(provider);
    }
    std::wstring headers = L"Content-Type: application/json\r\n";
    if (index == 0) {
        headers += L"Authorization: Bearer " + key + L"\r\n";
    } else {
        headers += L"anthropic-version: 2023-06-01\r\nx-api-key: " + key + L"\r\n";
    }
    const auto size = static_cast<DWORD>(body.size());
    if (!WinHttpSendRequest(request.get(), headers.c_str(), static_cast<DWORD>(headers.size()),
            const_cast<char*>(body.data()), size, size, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) {
        return TransportError(provider);
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
        return TransportError(provider);
    }
    const bool readErrorDetail = index == 0 && status == 429;
    if ((status < 200 || status >= 300) && !readErrorDetail) return HttpError(index, status);

    std::string response;
    for (;;) {
        char buffer[8192];
        DWORD received = 0;
        if (!WinHttpReadData(request.get(), buffer, sizeof(buffer), &received)) {
            return readErrorDetail ? HttpError(index, status) : TransportError(provider);
        }
        if (!received) break;
        if (response.size() + received > 1024 * 1024) {
            if (readErrorDetail) return HttpError(index, status);
            return {{}, L"The provider returned an oversized response."};
        }
        response.append(buffer, received);
    }
    if (readErrorDetail) return HttpError(index, status, response);
    try {
        const Apartment apartment;
        auto values = ParseRewrites(index, count, response);
        if (!values.empty()) return {std::move(values), {}};
    } catch (const winrt::hresult_error&) {
        // The provider returned a response that did not match the expected structure.
    }
    return {{}, L"The provider didn’t return the requested set of distinct rewrites. Try again."};
}

std::wstring ReadApiKey(int provider, bool& failed) {
    PCREDENTIALW raw = nullptr;
    if (!CredReadW(Providers[provider].credential, CRED_TYPE_GENERIC, 0, &raw)) {
        failed = GetLastError() != ERROR_NOT_FOUND;
        return {};
    }
    std::unique_ptr<CREDENTIALW, decltype(&CredFree)> credential(raw, CredFree);
    const auto count = credential->CredentialBlobSize / sizeof(wchar_t);
    failed = credential->CredentialBlobSize % sizeof(wchar_t) != 0;
    if (failed || !count) return {};
    std::wstring key(count, L'\0');
    std::memcpy(key.data(), credential->CredentialBlob, credential->CredentialBlobSize);
    if (!std::all_of(key.begin(), key.end(), [](wchar_t character) { return character >= 33 && character <= 126; })) {
        failed = true;
        return {};
    }
    return key;
}

bool WriteApiKey(int provider, const std::wstring& key) {
    CREDENTIALW credential{};
    credential.Type = CRED_TYPE_GENERIC;
    credential.TargetName = const_cast<wchar_t*>(Providers[provider].credential);
    credential.CredentialBlob = reinterpret_cast<LPBYTE>(const_cast<wchar_t*>(key.data()));
    credential.CredentialBlobSize = static_cast<DWORD>(key.size() * sizeof(wchar_t));
    credential.Persist = CRED_PERSIST_LOCAL_MACHINE;
    return CredWriteW(&credential, 0) != FALSE;
}

bool RemoveApiKey(int provider) {
    return CredDeleteW(Providers[provider].credential, CRED_TYPE_GENERIC, 0) || GetLastError() == ERROR_NOT_FOUND;
}

int CheckWindowsProvider() {
    try {
        const Apartment apartment;
        const std::wstring sentence = L"She said \"Bonjour\".\n你好。";
        JsonObject openAi = JsonObject::Parse(winrt::hstring(FromUtf8(BuildRequest(0, 2, 2, sentence))));
        JsonObject claude = JsonObject::Parse(winrt::hstring(FromUtf8(BuildRequest(1, 3, 2, sentence))));
        auto claudeMessage = claude.GetNamedArray(L"messages").GetObjectAt(0);
        if (std::wstring_view(openAi.GetNamedString(L"input")) != std::wstring_view(sentence) ||
            std::wstring_view(claudeMessage.GetNamedString(L"content")) != std::wstring_view(sentence) ||
            !BuildRequest(0, 2, 2, L" ").empty()) {
            return 1;
        }
        const std::string samples[] = {
            R"({"status":"completed","output":[{"type":"reasoning"},{"type":"message","content":[{"type":"output_text","text":"{\"rewrites\":[\" The first option. \",\"The second option.\"]}"}]}]})",
            R"({"stop_reason":"end_turn","content":[{"type":"text","text":"{\"rewrites\":[\" The first option. \",\"The second option.\"]}"}]})",
        };
        const std::vector<std::wstring> expected = {L"The first option.", L"The second option."};
        for (int provider = 0; provider < 2; ++provider) {
            if (ParseRewrites(provider, 2, samples[provider]) != expected ||
                !ParseRewrites(provider, 3, samples[provider]).empty()) return 2;
        }
        if (HttpError(0, 429, R"({"error":{"code":"credit_balance_exhausted"}})").error.find(L"credits are exhausted") == std::wstring::npos ||
            HttpError(0, 429, R"({"error":{"code":null,"type":"rate_limit_exceeded"}})").error.find(L"temporarily rate-limited") == std::wstring::npos) {
            return 4;
        }
        return 0;
    } catch (const winrt::hresult_error&) {
        return 3;
    }
}

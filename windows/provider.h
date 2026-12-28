#pragma once

#include <string>
#include <vector>

struct RewriteResponse {
    std::vector<std::wstring> rewrites;
    std::wstring error;
};

std::string BuildRequest(int provider, int tone, int count, const std::wstring& sentence);
RewriteResponse FetchRewrites(int provider, int count, const std::string& body, const std::wstring& key);
std::wstring ReadApiKey(int provider, bool& failed);
bool WriteApiKey(int provider, const std::wstring& key);
bool RemoveApiKey(int provider);
int CheckWindowsProvider();

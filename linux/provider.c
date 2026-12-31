#include "provider.h"

#include <curl/curl.h>
#include <cJSON.h>
#include <string.h>

extern const char *rephrase_limit_message(int provider, int status, const char *code, const char *type);

static const char *const names[] = {"OpenAI", "Claude"};
static const char *const endpoints[] = {
    "https://api.openai.com/v1/responses",
    "https://api.anthropic.com/v1/messages",
};

const char *provider_name(int provider) {
    return names[provider];
}

static const char *json_string(const cJSON *object, const char *field) {
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(object, field));
}

static void append_text(GString *text, const cJSON *content, const char *type) {
    const cJSON *block;
    cJSON_ArrayForEach(block, content) {
        const char *chunk = json_string(block, "text");
        if (chunk && g_strcmp0(json_string(block, "type"), type) == 0) {
            g_string_append(text, chunk);
        }
    }
}

static GPtrArray *parse_rewrites(int provider, int count, const char *body) {
    cJSON *response = cJSON_ParseWithOpts(body, NULL, 1);
    GString *text = g_string_new(NULL);
    if (provider == 0 && g_strcmp0(json_string(response, "status"), "completed") == 0) {
        const cJSON *message;
        cJSON_ArrayForEach(message, cJSON_GetObjectItemCaseSensitive(response, "output")) {
            if (g_strcmp0(json_string(message, "type"), "message") == 0) {
                append_text(text, cJSON_GetObjectItemCaseSensitive(message, "content"), "output_text");
            }
        }
    } else if (provider == 1 && g_strcmp0(json_string(response, "stop_reason"), "end_turn") == 0) {
        append_text(text, cJSON_GetObjectItemCaseSensitive(response, "content"), "text");
    }
    cJSON_Delete(response);
    cJSON *document = cJSON_ParseWithOpts(text->str, NULL, 1);
    g_string_free(text, TRUE);

    const cJSON *rewrites = cJSON_GetObjectItemCaseSensitive(document, "rewrites");
    GPtrArray *values = g_ptr_array_new_with_free_func(g_free);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if (cJSON_IsArray(rewrites) && cJSON_GetArraySize(rewrites) == count) {
        const cJSON *item;
        cJSON_ArrayForEach(item, rewrites) {
            const char *value = cJSON_GetStringValue(item);
            if (!value || !g_utf8_validate(value, -1, NULL)) break;
            char *trimmed = g_strstrip(g_strdup(value));
            if (!*trimmed || !g_hash_table_add(seen, g_utf8_casefold(trimmed, -1))) {
                g_free(trimmed);
                break;
            }
            g_ptr_array_add(values, trimmed);
        }
    }
    g_hash_table_unref(seen);
    cJSON_Delete(document);
    if ((int)values->len == count) return values;
    g_ptr_array_unref(values);
    return NULL;
}

static char *http_error(int provider, long status, const char *body) {
    if (status == 401 || status == 403) {
        return g_strdup_printf("%s denied access. Check your API key and permissions in Settings.", provider_name(provider));
    }
    if (status == 402 || status == 429) {
        cJSON *response = cJSON_ParseWithOpts(body, NULL, 1);
        const cJSON *error = cJSON_GetObjectItemCaseSensitive(response, "error");
        const char *message = rephrase_limit_message(provider, (int)status,
            json_string(error, "code"), json_string(error, "type"));
        cJSON_Delete(response);
        if (message) return g_strdup(message);
    }
    return g_strdup_printf("%s returned an error (HTTP %ld).", provider_name(provider), status);
}

static size_t write_body(char *data, size_t size, size_t count, void *context) {
    GString *body = context;
    size_t length = size * count;
    if (length > 1024 * 1024 - body->len) return 0;
    g_string_append_len(body, data, (gssize)length);
    return length;
}

RewriteResponse *fetch_rewrites(int provider, int count, const char *body, const char *key) {
    RewriteResponse *result = g_new0(RewriteResponse, 1);
    CURL *curl = curl_easy_init();
    if (!curl) {
        result->error = g_strdup("Couldn’t start the request. Try again.");
        return result;
    }

    g_autofree char *auth = g_strdup_printf(provider == 0 ? "Authorization: Bearer %s" : "x-api-key: %s", key);
    const char *header_values[] = {"Content-Type: application/json", auth,
        provider == 1 ? "anthropic-version: 2023-06-01" : NULL, NULL};
    struct curl_slist *headers = NULL;
    for (int index = 0; header_values[index]; ++index) {
        struct curl_slist *next = curl_slist_append(headers, header_values[index]);
        if (!next) {
            curl_slist_free_all(headers);
            curl_easy_cleanup(curl);
            result->error = g_strdup("Couldn’t start the request. Try again.");
            return result;
        }
        headers = next;
    }
    GString *response = g_string_new(NULL);

    curl_easy_setopt(curl, CURLOPT_URL, endpoints[provider]);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 65L);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_body);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, response);

    CURLcode transfer = curl_easy_perform(curl);
    if (transfer == CURLE_OPERATION_TIMEDOUT) {
        result->error = g_strdup("The request timed out. Try again.");
    } else if (transfer == CURLE_WRITE_ERROR) {
        result->error = g_strdup("The provider returned an oversized response.");
    } else if (transfer != CURLE_OK) {
        result->error = g_strdup_printf("Couldn’t reach %s. Check your connection and try again.", provider_name(provider));
    } else {
        long status = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
        if (status < 200 || status >= 300) {
            result->error = http_error(provider, status, response->str);
        } else {
            result->rewrites = parse_rewrites(provider, count, response->str);
            if (!result->rewrites) {
                result->error = g_strdup("The provider didn’t return the requested set of distinct rewrites. Try again.");
            }
        }
    }
    curl_easy_cleanup(curl);
    curl_slist_free_all(headers);
    g_string_free(response, TRUE);
    return result;
}

void rewrite_response_free(RewriteResponse *response) {
    if (!response) return;
    if (response->rewrites) g_ptr_array_unref(response->rewrites);
    g_free(response->error);
    g_free(response);
}

int rephrase_native_check(void) {
    const char *sentence = "She said \"Bonjour\".\n你好。";
    const char *samples[] = {
        "{\"status\":\"completed\",\"output\":[{\"type\":\"message\",\"content\":[{\"type\":\"output_text\",\"text\":\"{\\\"rewrites\\\":[\\\" The first option. \\\",\\\"The second option.\\\"]}\"}]}]}",
        "{\"stop_reason\":\"end_turn\",\"content\":[{\"type\":\"text\",\"text\":\"{\\\"rewrites\\\":[\\\"The first option.\\\",\\\"The second option.\\\"]}\"}]}",
    };
    for (int provider = 0; provider < 2; ++provider) {
        char *body = rephrase_request(provider, 2, 2, sentence);
        cJSON *request = body ? cJSON_ParseWithOpts(body, NULL, 1) : NULL;
        rephrase_free_request(body);
        const char *input = provider == 0 ? json_string(request, "input") :
            json_string(cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(request, "messages"), 0), "content");
        gboolean valid = g_strcmp0(input, sentence) == 0;
        cJSON_Delete(request);
        if (!valid) return 1;

        GPtrArray *values = parse_rewrites(provider, 2, samples[provider]);
        GPtrArray *wrong_count = parse_rewrites(provider, 3, samples[provider]);
        valid = values && !wrong_count &&
            strcmp(g_ptr_array_index(values, 0), "The first option.") == 0 &&
            strcmp(g_ptr_array_index(values, 1), "The second option.") == 0;
        if (values) g_ptr_array_unref(values);
        if (wrong_count) g_ptr_array_unref(wrong_count);
        if (!valid) return 2;
    }
    char *error = http_error(0, 429, "{\"error\":{\"code\":\"credit_balance_exhausted\"}}");
    gboolean valid = strstr(error, "credits are exhausted") != NULL;
    g_free(error);
    if (!valid) return 3;
    g_print("Both Linux provider fixtures passed.\n");
    return 0;
}

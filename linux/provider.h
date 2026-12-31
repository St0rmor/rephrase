#pragma once

#include <glib.h>

typedef struct {
    GPtrArray *rewrites;
    char *error;
} RewriteResponse;

extern char *rephrase_request(int provider, int tone, int count, const char *sentence);
extern void rephrase_free_request(char *request);

const char *provider_name(int provider);
RewriteResponse *fetch_rewrites(int provider, int count, const char *body, const char *key);
void rewrite_response_free(RewriteResponse *response);

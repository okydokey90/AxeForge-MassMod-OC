#pragma once
#include <stddef.h>

namespace http {
// GET over HTTP(S) with the built-in CA bundle. Returns a NUL-terminated heap
// buffer (caller frees) or NULL on failure/non-200. `quiet` skips the warning
// log, for callers that expect misses (swarm polling of offline miners).
char *get(const char *url, size_t max_len, int timeout_ms = 8000, bool quiet = false);
// POST a JSON (or empty) body to another AxeForge miner's API, with the header
// its API guard asks for. Returns the HTTP status, or -1 when it didn't answer.
int post_axeforge(const char *url, const char *body, int timeout_ms = 5000);
}

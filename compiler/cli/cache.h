#ifndef CEV_CLI_CACHE_H
#define CEV_CLI_CACHE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Streaming FIPS 180-4 SHA-256 context (plain value type, safe to copy for shared prefixes). */
typedef struct {
    uint32_t state[8];
    uint64_t bit_len;
    uint8_t buf[64];
    size_t buf_len;
} CevSha256;

void cev_sha256_init(CevSha256 *ctx);
void cev_sha256_update(CevSha256 *ctx, const void *data, size_t len);
void cev_sha256_update_u64(CevSha256 *ctx, uint64_t val);
/* Length-prefixed string update (prevents boundary ambiguity between adjacent fields). */
void cev_sha256_update_str(CevSha256 *ctx, const char *s);
/* Stream file bytes into the hash (length-prefixed). Returns false on open/read error. */
bool cev_sha256_update_file(CevSha256 *ctx, const char *path);
/* Enumerate all *.h files directly in `dir`, sort by filename, and hash name + contents. */
bool cev_sha256_update_dir_headers(CevSha256 *ctx, const char *dir);
/* Enumerate all *.c and *.h files directly in `dir`, sort by filename, and hash name + contents. */
bool cev_sha256_update_dir_sources(CevSha256 *ctx, const char *dir);
/* Finalize into 64 lowercase hex characters + NUL terminator. */
void cev_sha256_final_hex(CevSha256 *ctx, char out_hex[65]);

/* Content-addressed artifact cache rooted at `<root>/<ns>/<h[0..1]>/<hash><ext>`.
 * Designed as a reusable compiler infrastructure primitive: currently used for
 * runtime object caching (`ns = "rt-v1"`), extensible to future package/stdlib
 * build artifacts under separate versioned namespaces. */
typedef struct {
    char *root_dir;
    bool enabled;
} CevArtifactCache;

void cev_cache_init(CevArtifactCache *cache, const char *dir_override, bool disabled);
void cev_cache_destroy(CevArtifactCache *cache);

/* Look up an immutable cached artifact. Returns true and writes the full path to
 * `out_path` iff the artifact exists as a non-empty regular non-symlink file. */
bool cev_cache_lookup(const CevArtifactCache *cache,
                      const char *ns,
                      const char hex_key[65],
                      const char *ext,
                      char *out_path,
                      size_t out_cap);

/* Atomically publish `src_file` into the cache under `<root>/<ns>/<h[0..1]>/<hex_key><ext>`.
 * Safe under concurrent writers: never exposes partial writes and never overwrites
 * an existing published artifact. Best-effort: returns false on I/O/permission errors
 * without failing the caller's compilation. */
bool cev_cache_publish(const CevArtifactCache *cache,
                       const char *ns,
                       const char hex_key[65],
                       const char *ext,
                       const char *src_file);

#endif /* CEV_CLI_CACHE_H */

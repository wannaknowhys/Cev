/* C layout oracle compiled by Clang for differential struct layout verification. */

#include <stddef.h>
#include <stdint.h>

struct __attribute__((packed)) CHeader {
    uint8_t magic;
    uint8_t version;
    int64_t len;
};

struct __attribute__((packed)) CHeaderPadded {
    uint8_t magic;
    uint8_t version;
    uint8_t pad0[6];
    int64_t len;
};

struct __attribute__((aligned(64))) CCounter {
    uint8_t hits;
    uint8_t misses;
};

struct __attribute__((packed, aligned(8))) CWire {
    uint8_t kind;
    int64_t len;
};

struct __attribute__((packed, aligned(2))) CWire2 {
    uint8_t kind;
    int64_t len;
};

struct COuter {
    uint8_t tag;
    struct CWire wire;
    uint8_t mid;
    struct CCounter counter;
};

struct CNormal {
    uint8_t a;
    int64_t b;
};

struct __attribute__((packed)) CNestedPacked {
    uint8_t head;
    struct CNormal norm;
    struct CHeader hdr;
    uint8_t tail;
};

struct __attribute__((aligned(128))) CLine128 {
    uint64_t a;
    uint64_t b;
};

struct __attribute__((aligned(4096))) CPage4096 {
    uint64_t tag;
    uint8_t data[16];
};

struct CDeepMix {
    uint8_t a;
    struct CWire2 arr[3];
    struct CLine128 line;
    struct CPage4096 page;
};

typedef struct CLayoutTriple {
    uint64_t size;
    uint64_t align;
    uint64_t off0;
    uint64_t off1;
    uint64_t off2;
    uint64_t off3;
} CLayoutTriple;

void cev_diff_header(CLayoutTriple *out) {
    out->size = sizeof(struct CHeader);
    out->align = _Alignof(struct CHeader);
    out->off0 = offsetof(struct CHeader, magic);
    out->off1 = offsetof(struct CHeader, version);
    out->off2 = offsetof(struct CHeader, len);
    out->off3 = 0;
}

void cev_diff_header_padded(CLayoutTriple *out) {
    out->size = sizeof(struct CHeaderPadded);
    out->align = _Alignof(struct CHeaderPadded);
    out->off0 = offsetof(struct CHeaderPadded, magic);
    out->off1 = offsetof(struct CHeaderPadded, version);
    out->off2 = offsetof(struct CHeaderPadded, len);
    out->off3 = 0;
}

void cev_diff_counter(CLayoutTriple *out) {
    out->size = sizeof(struct CCounter);
    out->align = _Alignof(struct CCounter);
    out->off0 = offsetof(struct CCounter, hits);
    out->off1 = offsetof(struct CCounter, misses);
    out->off2 = 0;
    out->off3 = 0;
}

void cev_diff_wire(CLayoutTriple *out) {
    out->size = sizeof(struct CWire);
    out->align = _Alignof(struct CWire);
    out->off0 = offsetof(struct CWire, kind);
    out->off1 = offsetof(struct CWire, len);
    out->off2 = 0;
    out->off3 = 0;
}

void cev_diff_wire2_arr(CLayoutTriple *out) {
    out->size = sizeof(struct CWire2);
    out->align = _Alignof(struct CWire2);
    out->off0 = offsetof(struct CWire2, kind);
    out->off1 = offsetof(struct CWire2, len);
    out->off2 = sizeof(struct CWire2[3]);
    out->off3 = _Alignof(struct CWire2[3]);
}

void cev_diff_outer(CLayoutTriple *out) {
    out->size = sizeof(struct COuter);
    out->align = _Alignof(struct COuter);
    out->off0 = offsetof(struct COuter, tag);
    out->off1 = offsetof(struct COuter, wire);
    out->off2 = offsetof(struct COuter, mid);
    out->off3 = offsetof(struct COuter, counter);
}

void cev_diff_nested_packed(CLayoutTriple *out) {
    out->size = sizeof(struct CNestedPacked);
    out->align = _Alignof(struct CNestedPacked);
    out->off0 = offsetof(struct CNestedPacked, head);
    out->off1 = offsetof(struct CNestedPacked, norm);
    out->off2 = offsetof(struct CNestedPacked, hdr);
    out->off3 = offsetof(struct CNestedPacked, tail);
}

void cev_diff_deep_mix(CLayoutTriple *out) {
    out->size = sizeof(struct CDeepMix);
    out->align = _Alignof(struct CDeepMix);
    out->off0 = offsetof(struct CDeepMix, a);
    out->off1 = offsetof(struct CDeepMix, arr);
    out->off2 = offsetof(struct CDeepMix, line);
    out->off3 = offsetof(struct CDeepMix, page);
}

int64_t cev_diff_ffi_read_wire_len(const struct CWire *w) {
    return (int64_t)w->kind + w->len;
}

void cev_diff_ffi_mutate_outer(struct COuter *o) {
    o->tag = 77;
    o->wire.kind = 9;
    o->wire.len = 9876543210LL;
    o->mid = 55;
    o->counter.hits = 12;
    o->counter.misses = 34;
}

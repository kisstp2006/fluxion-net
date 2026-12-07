/* SPDX-License-Identifier: BSD-2-Clause */
/* Undoing an answer's compression: deflate (RFC 1951) inside gzip (RFC 1952)
 * or zlib (RFC 1950), the two an HTTP answer comes in when asked for
 * "gzip, deflate". Whole bodies: the compressed bytes in, the plain ones out.
 * Codes of up to 10 bits are looked up in one step; longer, rarer ones are
 * walked a bit at a time. */

enum { INFLATE_OK, INFLATE_BROKEN, INFLATE_TOO_LARGE, INFLATE_NO_MEMORY };
enum { FAST_BITS = 10 };

typedef struct inflate_bits {
    const uint8_t *in;
    size_t n, pos;
    uint64_t bits;
    int count;
    size_t over; /* zero bytes read past the end, to be given back */
} inflate_bits;

static void bits_refill(inflate_bits *b) {
    while (b->count <= 56) {
        uint64_t byte = 0;
        if (b->pos < b->n) byte = b->in[b->pos];
        else b->over++;
        b->pos++;
        b->bits |= byte << b->count;
        b->count += 8;
    }
}

static uint32_t bits_take(inflate_bits *b, int n) {
    if (b->count < n) bits_refill(b);
    uint32_t v = (uint32_t)(b->bits & ((1ull << n) - 1));
    b->bits >>= n, b->count -= n;
    return v;
}

/* Whether more was taken than there was. */
static int bits_overrun(const inflate_bits *b) { return b->over * 8 > (size_t)b->count; }

typedef struct huffman {
    uint16_t fast[1 << FAST_BITS]; /* symbol << 4 | length; 0 for a longer code */
    uint16_t count[16];
    uint16_t symbol[320];
} huffman;

static int huffman_build(huffman *h, const uint8_t *lengths, int n) {
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    memset(h->fast, 0, sizeof h->fast);
    for (int i = 0; i < n; i++) h->count[lengths[i]]++;
    h->count[0] = 0;
    int left = 1;
    for (int len = 1; len < 16; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return 0;
    }
    offs[1] = 0;
    for (int len = 1; len < 15; len++) offs[len + 1] = (uint16_t)(offs[len] + h->count[len]);
    for (int i = 0; i < n; i++)
        if (lengths[i]) h->symbol[offs[lengths[i]]++] = (uint16_t)i;
    /* The short codes' table: canonical codes, bit-reversed as they come. */
    unsigned code = 0;
    int index = 0;
    for (int len = 1; len <= FAST_BITS; len++) {
        for (int k = 0; k < h->count[len]; k++, code++, index++) {
            unsigned rev = 0;
            for (int b = 0; b < len; b++) rev |= ((code >> b) & 1u) << (len - 1 - b);
            for (unsigned fill = rev; fill < (1u << FAST_BITS); fill += 1u << len) h->fast[fill] = (uint16_t)(h->symbol[index] << 4 | len);
        }
        code <<= 1;
    }
    return 1;
}

static int huffman_decode(inflate_bits *b, const huffman *h) {
    if (b->count < 15) bits_refill(b);
    uint16_t e = h->fast[b->bits & ((1u << FAST_BITS) - 1)];
    if (e) {
        b->bits >>= e & 15, b->count -= e & 15;
        return e >> 4;
    }
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        code |= (int)bits_take(b, 1);
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count, first += count;
        first <<= 1, code <<= 1;
    }
    return -1;
}

typedef struct inflate_out {
    uint8_t *data;
    size_t len, cap;
    uint64_t max;
} inflate_out;

static int out_reserve(inflate_out *o, size_t more) {
    if (o->len + more <= o->cap) return INFLATE_OK;
    if ((uint64_t)(o->len + more) > o->max) return INFLATE_TOO_LARGE;
    size_t cap = o->cap ? o->cap : 64 * 1024;
    while (cap < o->len + more) cap *= 2;
    if ((uint64_t)cap > o->max) cap = (size_t)o->max;
    uint8_t *grown = realloc(o->data, cap);
    if (!grown) return INFLATE_NO_MEMORY;
    o->data = grown, o->cap = cap;
    return INFLATE_OK;
}

static const uint16_t length_base[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const uint8_t length_extra[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const uint16_t dist_base[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const uint8_t dist_extra[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static int inflate_codes(inflate_bits *b, inflate_out *o, const huffman *lit, const huffman *dist) {
    for (;;) {
        int sym = huffman_decode(b, lit);
        if (sym < 0 || bits_overrun(b)) return INFLATE_BROKEN;
        if (sym < 256) {
            if (o->len == o->cap) {
                int r = out_reserve(o, 1);
                if (r) return r;
            }
            o->data[o->len++] = (uint8_t)sym;
            continue;
        }
        if (sym == 256) return INFLATE_OK;
        sym -= 257;
        if (sym >= 29) return INFLATE_BROKEN;
        size_t len = length_base[sym] + bits_take(b, length_extra[sym]);
        int d = huffman_decode(b, dist);
        if (d < 0 || d >= 30) return INFLATE_BROKEN;
        size_t distance = dist_base[d] + bits_take(b, dist_extra[d]);
        if (distance > o->len || bits_overrun(b)) return INFLATE_BROKEN;
        int r = out_reserve(o, len);
        if (r) return r;
        uint8_t *to = o->data + o->len;
        const uint8_t *from = to - distance;
        if (distance >= len) memcpy(to, from, len);
        else
            for (size_t i = 0; i < len; i++) to[i] = from[i];
        o->len += len;
    }
}

static int inflate_raw(inflate_bits *b, inflate_out *o) {
    static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    huffman *lit = malloc(2 * sizeof *lit);
    if (!lit) return INFLATE_NO_MEMORY;
    huffman *dist = lit + 1;
    int last, r = INFLATE_OK;
    do {
        last = (int)bits_take(b, 1);
        uint32_t type = bits_take(b, 2);
        if (type == 0) {
            /* Stored: to a byte's edge, and its length. */
            b->bits >>= b->count & 7, b->count -= b->count & 7;
            uint32_t len = bits_take(b, 16), nlen = bits_take(b, 16);
            if ((len ^ 0xFFFFu) != nlen || bits_overrun(b)) {
                r = INFLATE_BROKEN;
                break;
            }
            /* Give back the whole bytes still held, and copy from the input. */
            size_t held = (size_t)b->count / 8;
            size_t at = b->pos - held;
            b->bits = 0, b->count = 0;
            if (b->over > held || at + len > b->n) {
                r = INFLATE_BROKEN;
                break;
            }
            b->over = 0;
            if ((r = out_reserve(o, len)) != INFLATE_OK) break;
            memcpy(o->data + o->len, b->in + at, len);
            o->len += len;
            b->pos = at + len;
        } else if (type == 1 || type == 2) {
            uint8_t lengths[320];
            if (type == 1) {
                int i = 0;
                for (; i < 144; i++) lengths[i] = 8;
                for (; i < 256; i++) lengths[i] = 9;
                for (; i < 280; i++) lengths[i] = 7;
                for (; i < 288; i++) lengths[i] = 8;
                huffman_build(lit, lengths, 288);
                memset(lengths, 5, 30);
                huffman_build(dist, lengths, 30);
            } else {
                int nlen = (int)bits_take(b, 5) + 257, ndist = (int)bits_take(b, 5) + 1, ncode = (int)bits_take(b, 4) + 4;
                if (nlen > 286 || ndist > 30) {
                    r = INFLATE_BROKEN;
                    break;
                }
                uint8_t code_lengths[19] = {0};
                for (int i = 0; i < ncode; i++) code_lengths[order[i]] = (uint8_t)bits_take(b, 3);
                if (!huffman_build(lit, code_lengths, 19)) {
                    r = INFLATE_BROKEN;
                    break;
                }
                int i = 0;
                while (i < nlen + ndist && r == INFLATE_OK) {
                    int sym = huffman_decode(b, lit);
                    if (sym < 0 || bits_overrun(b)) r = INFLATE_BROKEN;
                    else if (sym < 16) lengths[i++] = (uint8_t)sym;
                    else {
                        uint8_t value = 0;
                        int repeat;
                        if (sym == 16) {
                            if (i == 0) {
                                r = INFLATE_BROKEN;
                                break;
                            }
                            value = lengths[i - 1], repeat = 3 + (int)bits_take(b, 2);
                        } else if (sym == 17) repeat = 3 + (int)bits_take(b, 3);
                        else repeat = 11 + (int)bits_take(b, 7);
                        if (i + repeat > nlen + ndist) r = INFLATE_BROKEN;
                        else
                            while (repeat--) lengths[i++] = value;
                    }
                }
                if (r) break;
                if (lengths[256] == 0 || !huffman_build(lit, lengths, nlen) || !huffman_build(dist, lengths + nlen, ndist)) {
                    r = INFLATE_BROKEN;
                    break;
                }
            }
            if ((r = inflate_codes(b, o, lit, dist)) != INFLATE_OK) break;
        } else {
            r = INFLATE_BROKEN;
            break;
        }
        if (bits_overrun(b)) r = INFLATE_BROKEN;
    } while (!last && r == INFLATE_OK);
    free(lit);
    return r;
}

static uint32_t crc32_of(const uint8_t *p, size_t n) {
    uint32_t table[256];
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) c = table[(c ^ p[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static uint32_t adler32_of(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    while (n) {
        size_t run = n < 5552 ? n : 5552;
        n -= run;
        while (run--) a += *p++, b += a;
        a %= 65521, b %= 65521;
    }
    return b << 16 | a;
}

/* The trailer's bytes, after the deflate stream ended at a byte's edge. */
static const uint8_t *bits_rest(inflate_bits *b, size_t *left) {
    size_t held = (size_t)b->count / 8;
    size_t at = b->pos - held;
    if (b->over > held || at > b->n) return *left = 0, NULL;
    *left = b->n - at;
    return b->in + at;
}

static int fx_net_inflate(const uint8_t *in, size_t n, int gzip, uint64_t max, uint8_t **out, size_t *out_len) {
    inflate_out o = {NULL, 0, 0, max};
    size_t start = 0;
    int zlib = 0;
    if (gzip) {
        if (n < 18 || in[0] != 0x1f || in[1] != 0x8b || in[2] != 8) return INFLATE_BROKEN;
        uint8_t flags = in[3];
        start = 10;
        if (flags & 4) start += 2 + (size_t)(in[10] | in[11] << 8);
        if (flags & 8) {
            while (start < n && in[start]) start++;
            start++;
        }
        if (flags & 16) {
            while (start < n && in[start]) start++;
            start++;
        }
        if (flags & 2) start += 2;
        if (start + 8 > n) return INFLATE_BROKEN;
    } else if (n >= 2 && (in[0] & 0x0F) == 8 && ((in[0] << 8) | in[1]) % 31 == 0) {
        if (in[1] & 0x20) return INFLATE_BROKEN;
        zlib = 1, start = 2;
    }
    /* Otherwise a raw deflate stream, which some servers send as "deflate". */
    inflate_bits b = {in + start, n - start, 0, 0, 0, 0};
    int r = inflate_raw(&b, &o);
    if (r == INFLATE_OK) {
        b.bits >>= b.count & 7, b.count -= b.count & 7;
        size_t left;
        const uint8_t *rest = bits_rest(&b, &left);
        if (gzip) {
            if (left < 8) r = INFLATE_BROKEN;
            else {
                uint32_t crc = (uint32_t)rest[0] | (uint32_t)rest[1] << 8 | (uint32_t)rest[2] << 16 | (uint32_t)rest[3] << 24;
                uint32_t size = (uint32_t)rest[4] | (uint32_t)rest[5] << 8 | (uint32_t)rest[6] << 16 | (uint32_t)rest[7] << 24;
                if (size != (uint32_t)o.len || crc != crc32_of(o.data, o.len)) r = INFLATE_BROKEN;
            }
        } else if (zlib) {
            if (left < 4) r = INFLATE_BROKEN;
            else if (((uint32_t)rest[0] << 24 | (uint32_t)rest[1] << 16 | (uint32_t)rest[2] << 8 | rest[3]) != adler32_of(o.data, o.len)) r = INFLATE_BROKEN;
        }
    }
    if (r != INFLATE_OK) {
        free(o.data);
        return r;
    }
    *out = o.data ? o.data : malloc(1);
    *out_len = o.len;
    return *out ? INFLATE_OK : INFLATE_NO_MEMORY;
}

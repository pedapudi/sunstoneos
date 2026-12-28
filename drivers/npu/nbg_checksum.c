#include "nbg_checksum.h"
#include "nbg_model.h"
#include "nbg_crc.h"

static uint32_t word(const unsigned char *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t crc(const unsigned char *data, size_t bytes)
{
    return ~nbg_crc_update(UINT32_MAX, data, bytes);
}

static enum nbg_checksum_result directory(const unsigned char *data, size_t bytes,
                                           struct nbg_checksum *out)
{
    struct nbg_model model;
    if (nbg_model_open(data, bytes, &model) != NBG_DECODE_OK)
        return NBG_CHECKSUM_INVALID;
    /* The inspected writer emits header, subheader, and directory consecutively.
     * Other placements can be decoded, but their CRC coverage is not established. */
    if (word(data + 24) != 48 || word(data + 48) != 60)
        return NBG_CHECKSUM_INVALID;
    size_t start = 60 + (size_t)word(data + 56) * 44;
    for (unsigned i = 0; i < NBG_SECTION_COUNT; ++i)
        if (model.sections[i].bytes && model.sections[i].offset < start)
            return NBG_CHECKSUM_INVALID;
    const struct nbg_section *sums = &model.sections[NBG_SECTION_CHECKSUM];
    if (!sums->bytes || sums->bytes > (NBG_SECTION_COUNT - 1) * 8)
        return NBG_CHECKSUM_INVALID;
    uint64_t seen = 0;
    for (uint32_t at = 0; at < sums->bytes; at += 8) {
        unsigned kind = word(data + sums->offset + at);
        if (!kind || kind >= NBG_SECTION_COUNT || !model.sections[kind - 1].bytes)
            return NBG_CHECKSUM_INVALID;
        uint64_t bit = UINT64_C(1) << (kind - 1);
        if (seen & bit) return NBG_CHECKSUM_INVALID;
        seen |= bit;
    }
    /* SaveSectionBuffer in the pinned writer seeks to each section offset and
     * accumulates only its declared payload. Alignment gaps are excluded. Keep
     * the admitted layout canonical: ordered payloads, zero gaps, no trailer.
     * nbg_model_open separately bounds every section and section-relative table. */
    uint32_t value = UINT32_MAX;
    /* A listed section's own CRC is accumulated in the same walk: each chunk is fed to both CRCs while it is in the cache, so
     * the graph is read from memory once. A listed section no entry matches exactly is read again afterwards. */
    uint32_t part[NBG_SECTION_COUNT];
    uint64_t done = 0;
    for (unsigned i = 0; i < NBG_SECTION_COUNT; ++i) part[i] = UINT32_MAX;
    size_t end = start;
    for (uint32_t entry = 0; entry < word(data + 56); ++entry) {
        const unsigned char *p = data + 60 + entry * 44;
        size_t offset = word(p + 4), length = word(p + 12);
        if (!length) continue;
        if (offset < end) return NBG_CHECKSUM_INVALID;
        for (size_t i = end; i < offset; ++i)
            if (data[i]) return NBG_CHECKSUM_INVALID;
        /* The checksum section's own stored words count as zero; everything else is read as it is, in runs. */
        const size_t stop = offset + length, sum_begin = sums->offset, sum_end = (size_t)sums->offset + sums->bytes;
        unsigned own = 0;
        for (uint32_t at = 0; at < sums->bytes; at += 8) {
            const unsigned kind = word(data + sums->offset + at);
            if (model.sections[kind - 1].offset == offset && model.sections[kind - 1].bytes == length &&
                kind != NBG_SECTION_CHECKSUM && !(done >> (kind - 1) & 1)) { own = kind; break; }
        }
        for (size_t i = offset; i < stop;) {
            if (i >= sum_begin && i < sum_end) {
                const unsigned char b = ((i - sum_begin) & 7) >= 4 ? 0 : data[i];
                value = nbg_crc_update(value, &b, 1);
                ++i;
            } else {
                const size_t next = i < sum_begin && sum_begin < stop ? sum_begin : stop;
                if (own) {
                    for (size_t chunk; i < next; i += chunk) {
                        chunk = next - i < 4096 ? next - i : 4096;
                        value = nbg_crc_update(value, data + i, chunk);
                        part[own - 1] = nbg_crc_update(part[own - 1], data + i, chunk);
                    }
                } else {
                    value = nbg_crc_update(value, data + i, next - i);
                    i = next;
                }
            }
        }
        if (own && !(sum_begin < stop && offset < sum_end)) done |= UINT64_C(1) << (own - 1);
        end = stop;
    }
    if (end != bytes) return NBG_CHECKSUM_INVALID;
    struct nbg_checksum check = {word(data + 12), ~value};
    if (check.stored == check.computed) {
        for (uint32_t at = 0; at < sums->bytes; at += 8) {
            unsigned kind = word(data + sums->offset + at);
            const struct nbg_section *s = &model.sections[kind - 1];
            struct nbg_checksum section = {word(data + sums->offset + at + 4),
                                          done >> (kind - 1) & 1 ? ~part[kind - 1] : crc(data + s->offset, s->bytes)};
            if (section.stored != section.computed) {
                *out = section;
                return NBG_CHECKSUM_MISMATCH;
            }
        }
    }
    *out = check;
    return check.stored == check.computed ? NBG_CHECKSUM_MATCH : NBG_CHECKSUM_MISMATCH;
}

enum nbg_checksum_result nbg_checksum_verify(const void *input, size_t bytes,
                                             struct nbg_checksum *out)
{
    uintptr_t begin = (uintptr_t)input, result = (uintptr_t)out;
    if (!input || !out || bytes < NBG_MODEL_DIRECTORY_HEADER_BYTES ||
        bytes > UINTPTR_MAX - begin || sizeof(*out) > UINTPTR_MAX - result ||
        (begin < result + sizeof(*out) && result < begin + bytes)) return NBG_CHECKSUM_INVALID;
    const unsigned char *data = input;
    if (word(data) != 0x4e4d5056) return NBG_CHECKSUM_INVALID;
    if (word(data + 4) == NBG_MODEL_DIRECTORY_VERSION) return directory(data, bytes, out);
    if (word(data + 4) != NBG_MODEL_VERSION || bytes < NBG_MODEL_HEADER_BYTES)
        return NBG_CHECKSUM_INVALID;
    static const unsigned char zero[4];
    uint32_t value = nbg_crc_update(UINT32_MAX, data, 108);
    value = nbg_crc_update(value, zero, 4);
    value = nbg_crc_update(value, data + 112, bytes - 112);
    struct nbg_checksum check = {word(data + 108), ~value};
    *out = check;
    return check.stored == check.computed ? NBG_CHECKSUM_MATCH : NBG_CHECKSUM_MISMATCH;
}

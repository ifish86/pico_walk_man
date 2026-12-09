/* CD-Text decoding. See cd_text.h for the format and how it was verified. */
#include "cd_text.h"

#include <string.h>

uint16_t cd_text_crc(const uint8_t *pack) {
    uint16_t crc = 0;
    for (unsigned i = 0; i < 16u; i++) {
        crc ^= (uint16_t)((uint16_t)pack[i] << 8);
        for (unsigned b = 0; b < 8u; b++) {
            crc = (crc & 0x8000u) ? (uint16_t)((crc << 1) ^ 0x1021u)
                                  : (uint16_t)(crc << 1);
        }
    }
    return (uint16_t)~crc;
}

bool cd_text_pack_crc_ok(const uint8_t *pack) {
    uint16_t stored = (uint16_t)(((uint16_t)pack[16] << 8) | pack[17]);
    if (stored == 0u) {
        return true; /* not computed by the pressing plant; see the header */
    }
    return stored == cd_text_crc(pack);
}

size_t cd_text_payload_bytes(const uint8_t *resp, size_t got) {
    if (resp == NULL || got < CD_TEXT_HEADER_BYTES) {
        return 0;
    }
    /* The length field excludes its own two bytes. */
    size_t len = ((size_t)resp[0] << 8) | resp[1];
    if (len < 2u) {
        return 0;
    }
    size_t payload = len - 2u;

    /* Never trust the header over what actually arrived. */
    size_t arrived = got - CD_TEXT_HEADER_BYTES;
    if (payload > arrived) {
        payload = arrived;
    }
    return payload - (payload % CD_TEXT_PACK_BYTES);
}

void cd_text_init(cd_text_t *t) {
    if (t == NULL) {
        return;
    }
    memset(t, 0, sizeof(*t));
    /* Offset 0 is the empty string, so "absent" needs no separate flag. */
    t->arena[0] = '\0';
    t->arena_used = 1u;
}

/* Copy `len` bytes into the arena and return the offset, or 0 if it will not
 * fit. Returning 0 is the empty string, which is exactly the right fallback. */
static uint16_t arena_add(cd_text_t *t, const char *s, uint16_t len) {
    if (len == 0u) {
        return 0u;
    }
    if ((size_t)t->arena_used + len + 1u > CD_TEXT_ARENA_BYTES) {
        t->arena_full = true;
        return 0u;
    }
    uint16_t off = t->arena_used;
    memcpy(&t->arena[off], s, len);
    t->arena[off + len] = '\0';
    t->arena_used = (uint16_t)(off + len + 1u);
    return off;
}

/*
 * One text stream: the NUL-separated items for a single pack type.
 *
 * `track` is which track the item being accumulated belongs to. It comes from
 * the first pack's ID2 and then advances on every NUL, because ID2 only names
 * where a pack starts -- the pack that begins in track 1 can finish track 1
 * and carry the whole of track 2 as well.
 */
typedef struct {
    char     buf[CD_TEXT_ITEM_MAX];
    uint16_t len;
    uint8_t  track;
    bool     started;
    bool     overflowed;
} stream_t;

static void stream_commit(cd_text_t *t, stream_t *st, bool performer) {
    uint16_t off = arena_add(t, st->buf, st->len);
    if (st->overflowed) {
        t->truncated++;
        st->overflowed = false;
    }

    cd_text_item_t *item = (st->track == 0u)
                               ? &t->disc
                               : ((st->track < CD_TEXT_MAX_TRACKS)
                                      ? &t->track[st->track] : NULL);
    if (item != NULL && off != 0u) {
        /*
         * First writer wins. A single-byte item is usually the 0x09 "same as
         * the previous track" convention rather than a real title, and
         * overwriting a good string with it would be a downgrade.
         */
        if (performer) {
            if (item->performer == 0u) { item->performer = off; }
        } else {
            if (item->title == 0u) { item->title = off; }
        }
    }
    st->len = 0u;
    if (st->track < 0xffu) {
        st->track++;
    }
}

static void stream_feed(cd_text_t *t, stream_t *st, const uint8_t *text,
                        bool performer) {
    for (unsigned i = 0; i < 12u; i++) {
        uint8_t ch = text[i];
        if (ch == 0u) {
            stream_commit(t, st, performer);
            continue;
        }
        if (st->len < CD_TEXT_ITEM_MAX - 1u) {
            st->buf[st->len++] = (char)ch;
        } else {
            st->overflowed = true;
        }
    }
}

bool cd_text_parse(cd_text_t *t, const uint8_t *packs, size_t bytes,
                   uint8_t block) {
    if (t == NULL || packs == NULL) {
        return false;
    }

    stream_t titles = {0};
    stream_t performers = {0};
    uint8_t  size_info[36];
    uint8_t  size_packs = 0;
    memset(size_info, 0, sizeof(size_info));

    size_t count = bytes / CD_TEXT_PACK_BYTES;
    if (count > CD_TEXT_MAX_PACKS) {
        count = CD_TEXT_MAX_PACKS;
    }

    for (size_t i = 0; i < count; i++) {
        const uint8_t *p = &packs[i * CD_TEXT_PACK_BYTES];
        t->packs_seen++;

        /* ID4: DBCC in bit 7, block in bits 6:4, character position in 3:0. */
        if (((p[3] >> 4) & 0x07u) != block) {
            continue;
        }
        if (!cd_text_pack_crc_ok(p)) {
            t->bad_crc++;
            continue; /* its text is lost, and the stream around it suffers */
        }
        t->packs_used++;

        switch (p[0]) {
            case CD_TEXT_PACK_TITLE:
                /* Between items, ID2 is authoritative -- which is also how
                 * the stream resynchronises after a pack is dropped. */
                if (!titles.started || titles.len == 0u) {
                    titles.track = p[1];
                    titles.started = true;
                }
                stream_feed(t, &titles, &p[4], false);
                break;

            case CD_TEXT_PACK_PERFORMER:
                if (!performers.started || performers.len == 0u) {
                    performers.track = p[1];
                    performers.started = true;
                }
                stream_feed(t, &performers, &p[4], true);
                break;

            case CD_TEXT_PACK_SIZE:
                if (size_packs < 3u) {
                    memcpy(&size_info[size_packs * 12u], &p[4], 12u);
                    size_packs++;
                }
                break;

            default:
                break; /* genre, ISRC, messages: not needed yet */
        }
    }

    if (size_packs > 0u) {
        t->charset = size_info[0];
        t->first_track = size_info[1];
        t->last_track = size_info[2];
    }
    if (size_packs == 3u && block < 8u) {
        t->language = size_info[28u + block];
    }

    return t->disc.title != 0u || t->disc.performer != 0u ||
           t->track[1].title != 0u || t->track[1].performer != 0u;
}

static const char *at(const cd_text_t *t, uint16_t off) {
    if (off == 0u || off >= CD_TEXT_ARENA_BYTES) {
        return "";
    }
    return &t->arena[off];
}

const char *cd_text_disc_title(const cd_text_t *t) {
    return (t == NULL) ? "" : at(t, t->disc.title);
}

const char *cd_text_disc_performer(const cd_text_t *t) {
    return (t == NULL) ? "" : at(t, t->disc.performer);
}

const char *cd_text_track_title(const cd_text_t *t, uint8_t track) {
    if (t == NULL || track == 0u || track >= CD_TEXT_MAX_TRACKS) {
        return "";
    }
    return at(t, t->track[track].title);
}

const char *cd_text_track_performer(const cd_text_t *t, uint8_t track) {
    if (t == NULL || track == 0u || track >= CD_TEXT_MAX_TRACKS) {
        return "";
    }
    return at(t, t->track[track].performer);
}

bool cd_text_present(const cd_text_t *t) {
    return t != NULL && t->arena_used > 1u;
}

const char *cd_text_charset_str(uint8_t charset) {
    switch (charset) {
        case 0x00: return "ISO 8859-1 / ASCII";
        case 0x01: return "ISO 8859-1";
        case 0x80: return "MS-JIS";
        default:   return "unknown";
    }
}

const char *cd_text_language_str(uint8_t language) {
    /* EBU Tech 3264 appendix 3. Only the codes likely on a CD are named. */
    switch (language) {
        case 0x00: return "unknown";
        case 0x08: return "German";
        case 0x09: return "English";
        case 0x0a: return "Spanish";
        case 0x0f: return "French";
        case 0x15: return "Italian";
        case 0x1d: return "Dutch";
        case 0x27: return "Swedish";
        default:   return "other";
    }
}

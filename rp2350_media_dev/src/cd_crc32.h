/*
 * CRC-32 (the zlib/PNG variety: reflected, polynomial 0xEDB88320, initial and
 * final inversion). Pure C -- no SDK dependencies, host-testable.
 *
 * The exact variant matters: it is chosen so that Python's zlib.crc32() and
 * `cksum`-style tooling on the host produce the same value over the same
 * bytes, which is what lets tools/cdcmp.py check a whole-track checksum
 * against a reference rip without transferring the track over the UART.
 */
#ifndef CD_CRC32_H
#define CD_CRC32_H

#include <stddef.h>
#include <stdint.h>

/* Start with 0, feed successive blocks, use the result directly. Matches
 * zlib.crc32(data, crc) exactly, so it can be accumulated across chunks. */
uint32_t cd_crc32_update(uint32_t crc, const uint8_t *buf, size_t len);

#endif

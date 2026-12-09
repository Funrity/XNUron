#ifndef XN_DMG_H
#define XN_DMG_H
#include <stdint.h>
#include <stddef.h>
/* 0.4.776: lazy read-only view of an Apple UDIF .dmg stored inside the IPSW (the rootfs image), whole disk incl. GPT, 512-byte sectors. */
typedef int (*DmgReadAt)(void *ud, uint64_t off, void *buf, size_t len);   /* 0 = ok */
typedef struct DmgRun { uint32_t type; uint64_t sec, n, coff, clen; } DmgRun;
typedef struct Dmg { DmgReadAt rd; void *ud; uint64_t base, fork; DmgRun *runs; size_t nr; uint64_t nsec;
  struct { size_t run; uint8_t *d; uint64_t tick; } cache[8]; uint64_t tick; uint64_t hits, miss, errs, unsup; uint32_t typecnt[8]; } Dmg;
int dmg_open(Dmg *d, DmgReadAt rd, void *ud, uint64_t base, uint64_t size, char *why, size_t wc);
int dmg_read(Dmg *d, uint64_t off, void *buf, size_t len);   /* 0 = ok; holes read as zeros */
#endif

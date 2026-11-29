/* PG14 visibilitymap.c mapping, shared by DM WAL tracking and page redo. */
#ifndef DM_VM_H
#define DM_VM_H
#include "access/visibilitymapdefs.h"
#include "storage/bufpage.h"
#define DM_HEAPBLOCKS_PER_BYTE (BITS_PER_BYTE / BITS_PER_HEAPBLOCK)
#define DM_HEAPBLOCKS_PER_PAGE ((BLCKSZ - MAXALIGN(SizeOfPageHeaderData)) * DM_HEAPBLOCKS_PER_BYTE)
#define HEAPBLK_TO_MAPBLOCK(x) ((x) / DM_HEAPBLOCKS_PER_PAGE)
#define HEAPBLK_TO_MAPBYTE(x) (((x) % DM_HEAPBLOCKS_PER_PAGE) / DM_HEAPBLOCKS_PER_BYTE)
#define HEAPBLK_TO_OFFSET(x) (((x) % DM_HEAPBLOCKS_PER_BYTE) * BITS_PER_HEAPBLOCK)
#endif

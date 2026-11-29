/* OpenAurora/Polar single-page redo, adapted for Neon PG14. */
#ifndef DM_PAGE_REDO_H
#define DM_PAGE_REDO_H

#include "access/xlogutils.h"
#include "storage/buf_internals.h"

static inline BufferTag
DMRecordTag(XLogReaderState *record, uint8 id)
{
	BufferTag tag;

	if (!XLogRecGetBlockTag(record, id, &tag.rnode, &tag.forkNum, &tag.blockNum))
		elog(ERROR, "missing DM redo block %u", id);
	return tag;
}

/* The caller owns the target's pin, exclusive content lock and input I/O. */
static inline XLogRedoAction
DMReadRedoBlock(XLogReaderState *record, uint8 id, Buffer *buf)
{
	BufferTag tag = DMRecordTag(record, id);
	BufferDesc *desc = GetBufferDescriptor(*buf - 1);
	Page page = BufferGetPage(*buf);

	if (!BUFFERTAGS_EQUAL(tag, desc->tag))
		elog(ERROR, "DM redo requested another buffer");
	if (XLogRecBlockImageApply(record, id))
	{
		if (!RestoreBlockImage(record, id, page))
			elog(ERROR, "could not restore DM redo image");
		if (!PageIsNew(page))
			PageSetLSN(page, record->EndRecPtr);
		return BLK_RESTORED;
	}
	return BLK_NEEDS_REDO;
}

static inline void
DMInitRedoBlock(XLogReaderState *record, uint8 id, Buffer *buf)
{
	BufferTag tag = DMRecordTag(record, id);
	BufferDesc *desc = GetBufferDescriptor(*buf - 1);
	if (!BUFFERTAGS_EQUAL(tag, desc->tag))
		elog(ERROR, "DM redo initialized another buffer");
	MemSet(BufferGetPage(*buf), 0, BLCKSZ);
}

extern XLogRedoAction dm_heap_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_heap2_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_btree_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_gin_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_gist_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_spg_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_brin_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_hash_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_generic_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);
extern XLogRedoAction dm_seq_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer);

#endif

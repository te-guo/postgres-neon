/* Target-page redo adapted from OpenAurora polar_sequence_xlog_idx.c.
 * Included here to share PG14 resource-manager page primitives.
 *
 * Portions Copyright (c) 1996-2018, PostgreSQL Global Development Group
 * Portions Copyright (c) 1994, Regents of the University of California
 * Portions Copyright (c) 2021, Alibaba Group Holding limited
 */
#include "access/dm_page_redo.h"

static bool
dm_seq_redo_page(XLogReaderState *record, Page page)
{
	Page		localpage;
	char	   *item;
	Size		itemsz;
	xl_seq_rec *xlrec = (xl_seq_rec *) XLogRecGetData(record);
	sequence_magic *sm;

	/* Build the complete sequence image before copying it into the target. */
	localpage = (Page) palloc(BLCKSZ);

	PageInit(localpage, BLCKSZ, sizeof(sequence_magic));
	sm = (sequence_magic *) PageGetSpecialPointer(localpage);
	sm->magic = SEQ_MAGIC;

	item = (char *) xlrec + sizeof(xl_seq_rec);
	itemsz = XLogRecGetDataLen(record) - sizeof(xl_seq_rec);

	if (PageAddItem(localpage, (Item) item, itemsz,
					FirstOffsetNumber, false, false) == InvalidOffsetNumber)
	{
		pfree(localpage);
		return false;
	}

	PageSetLSN(localpage, record->EndRecPtr);

	memcpy(page, localpage, BLCKSZ);
	pfree(localpage);
	return true;
}

XLogRedoAction
dm_seq_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
	uint8		info = XLogRecGetInfo(record) & ~XLR_INFO_MASK;
	BufferTag	page_tag;

	if (info != XLOG_SEQ_LOG)
		elog(ERROR, "dm_seq_idx_redo: unknown op code %u", info);

	page_tag = DMRecordTag(record, 0);
	if (!BUFFERTAGS_EQUAL(*tag, page_tag))
		return BLK_NOTFOUND;

	DMInitRedoBlock(record, 0, buffer);
	if (!dm_seq_redo_page(record, BufferGetPage(*buffer)))
		elog(ERROR, "dm_seq_idx_redo: failed to add item to page");
	return BLK_NEEDS_REDO;
}

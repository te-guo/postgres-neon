/* Target-page redo adapted from OpenAurora generic_xlog_idx.c.
 * Included here to share PG14 resource-manager page primitives. */
#include "access/dm_page_redo.h"

XLogRedoAction
dm_generic_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
	uint8		block_id;

	Assert(record->max_block_id < MAX_GENERIC_XLOG_PAGES);
	for (block_id = 0; block_id <= record->max_block_id; block_id++)
	{
		BufferTag	page_tag;
		XLogRedoAction action;

		if (!XLogRecHasBlockRef(record, block_id))
			continue;
		page_tag = DMRecordTag(record, block_id);
		if (!BUFFERTAGS_EQUAL(*tag, page_tag))
			continue;

		action = DMReadRedoBlock(record, block_id, buffer);
		if (action == BLK_NEEDS_REDO)
		{
			Page		page = BufferGetPage(*buffer);
			PageHeader	header = (PageHeader) page;
			Size		size;
			char	   *delta = XLogRecGetBlockData(record, block_id, &size);

			applyPageRedo(page, delta, size);
			/* Generic WAL omits the page hole from its delta. */
			memset(page + header->pd_lower, 0, header->pd_upper - header->pd_lower);
			PageSetLSN(page, record->EndRecPtr);
		}
		return action;
	}
	return BLK_NOTFOUND;
}

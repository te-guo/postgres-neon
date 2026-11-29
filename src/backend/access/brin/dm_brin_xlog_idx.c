/* Target-page redo adapted from OpenAurora brin_xlog_idx.c.
 * Included here to share PG14 resource-manager page primitives. */
#include "access/dm_page_redo.h"

static XLogRedoAction
dm_brin_xlog_createidx(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    xl_brin_createidx *xlrec = (xl_brin_createidx *) XLogRecGetData(record);
    Page        page;
    BufferTag   meta_tag;

    meta_tag = DMRecordTag(record, 0);

    if (!BUFFERTAGS_EQUAL(meta_tag, *tag))
        return BLK_NOTFOUND;

    /* create the index' metapage */
    DMInitRedoBlock(record, 0, buffer);
    Assert(BufferIsValid(*buffer));
    page = (Page) BufferGetPage(*buffer);
    brin_metapage_init(page, xlrec->pagesPerRange, xlrec->version);
    PageSetLSN(page, lsn);

    return BLK_NEEDS_REDO;
}

static XLogRedoAction
dm_brin_xlog_insert_update(XLogReaderState *record,
                              xl_brin_insert *xlrec, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    XLogRedoAction action = BLK_NOTFOUND;
    Page        page;
    BufferTag   index_tag, revmap_tag;

    index_tag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, index_tag))
    {
        /*
         * If we inserted the first and only tuple on the page, re-initialize the
         * page from scratch.
         */
        if (XLogRecGetInfo(record) & XLOG_BRIN_INIT_PAGE)
        {
            DMInitRedoBlock(record, 0, buffer);
            page = BufferGetPage(*buffer);
            brin_page_init(page, BRIN_PAGETYPE_REGULAR);
            action = BLK_NEEDS_REDO;
        }
        else
            action = DMReadRedoBlock(record, 0, buffer);

        /* insert the index item into the page */
        if (action == BLK_NEEDS_REDO)
        {
            OffsetNumber offnum;
            BrinTuple  *tuple;
            Size        tuplen;

            tuple = (BrinTuple *) XLogRecGetBlockData(record, 0, &tuplen);

            Assert(tuple->bt_blkno == xlrec->heapBlk);

            page = (Page) BufferGetPage(*buffer);
            offnum = xlrec->offnum;

            if (PageGetMaxOffsetNumber(page) + 1 < offnum)
            {
                elog(ERROR, "dm_brin_xlog_insert_update: invalid max offset number, page_max_off=%ld, offnum=%d",
                     PageGetMaxOffsetNumber(page), offnum);
            }

            offnum = PageAddItem(page, (Item) tuple, tuplen, offnum, true, false);

            if (offnum == InvalidOffsetNumber)
            {
                elog(ERROR, "dm_brin_xlog_insert_update: failed to add tuple");
            }

            PageSetLSN(page, lsn);
        }

        return action;
    }

    revmap_tag = DMRecordTag(record, 1);

    if (BUFFERTAGS_EQUAL(*tag, revmap_tag))
    {
        /* update the revmap */
        action = DMReadRedoBlock(record, 1, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            ItemPointerData tid;

            ItemPointerSet(&tid, index_tag.blockNum, xlrec->offnum);
            page = (Page) BufferGetPage(*buffer);

            brinSetHeapBlockItemptr(*buffer, xlrec->pagesPerRange, xlrec->heapBlk,
                                    tid);
            PageSetLSN(page, lsn);
        }
    }

    return action;
}

static XLogRedoAction
dm_brin_xlog_insert(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    xl_brin_insert *xlrec = (xl_brin_insert *) XLogRecGetData(record);

    return dm_brin_xlog_insert_update(record, xlrec, tag, buffer);
}

static XLogRedoAction
dm_brin_xlog_update(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    xl_brin_update *xlrec = (xl_brin_update *) XLogRecGetData(record);
    XLogRedoAction action = BLK_NOTFOUND;
    BufferTag old_tag;

    old_tag = DMRecordTag(record, 2);

    if (BUFFERTAGS_EQUAL(*tag, old_tag))
    {
        /* First remove the old tuple */
        action = DMReadRedoBlock(record, 2, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            Page        page;
            OffsetNumber offnum;

            page = (Page) BufferGetPage(*buffer);

            offnum = xlrec->oldOffnum;

            PageIndexTupleDeleteNoCompact(page, offnum);

            PageSetLSN(page, lsn);
        }

        return action;
    }

    /* Then insert the new tuple and update revmap, like in an insertion. */
    return dm_brin_xlog_insert_update(record, &xlrec->insert, tag, buffer);
}

static XLogRedoAction
dm_brin_xlog_samepage_update(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    XLogRedoAction action = BLK_NOTFOUND;
    xl_brin_samepage_update *xlrec;
    BufferTag page_tag;

    page_tag = DMRecordTag(record, 0);

    if (!BUFFERTAGS_EQUAL(page_tag, *tag))
        return action;

    xlrec = (xl_brin_samepage_update *) XLogRecGetData(record);
    action = DMReadRedoBlock(record, 0, buffer);

    if (action == BLK_NEEDS_REDO)
    {
        Size        tuplen;
        BrinTuple  *brintuple;
        Page        page;
        OffsetNumber offnum;

        brintuple = (BrinTuple *) XLogRecGetBlockData(record, 0, &tuplen);

        page = (Page) BufferGetPage(*buffer);

        offnum = xlrec->offnum;

        if (!PageIndexTupleOverwrite(page, offnum, (Item) brintuple, tuplen))
        {
            elog(ERROR, "dm_brin_xlog_samepage_update: failed to replace tuple");
        }

        PageSetLSN(page, lsn);
    }

    return action;
}

static XLogRedoAction
dm_brin_xlog_revmap_extend(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    XLogRedoAction action = BLK_NOTFOUND;
    xl_brin_revmap_extend *xlrec;
    Page        page;
    BlockNumber targetBlk;
    BufferTag  meta_tag, revmap_tag;

    xlrec = (xl_brin_revmap_extend *) XLogRecGetData(record);

    XLogRecGetBlockTag(record, 1, NULL, NULL, &targetBlk);
    Assert(xlrec->targetBlk == targetBlk);

    meta_tag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, meta_tag))
    {
        /* Update the metapage */
        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            Page        metapg;
            BrinMetaPageData *metadata;

            metapg = BufferGetPage(*buffer);
            metadata = (BrinMetaPageData *) PageGetContents(metapg);

            Assert(metadata->lastRevmapPage == xlrec->targetBlk - 1);
            metadata->lastRevmapPage = xlrec->targetBlk;

            PageSetLSN(metapg, lsn);

            ((PageHeader) metapg)->pd_lower =
                    ((char *) metadata + sizeof(BrinMetaPageData)) - (char *) metapg;
        }

        return action;
    }

    revmap_tag = DMRecordTag(record, 1);

    if (BUFFERTAGS_EQUAL(*tag, revmap_tag))
    {
        /*
         * Re-init the target block as a revmap page.  There's never a full- page
         * image here.
         */
        DMInitRedoBlock(record, 1, buffer);
        page = (Page) BufferGetPage(*buffer);
        brin_page_init(page, BRIN_PAGETYPE_REVMAP);

        PageSetLSN(page, lsn);
        action = BLK_NEEDS_REDO;
    }

    return action;
}

static XLogRedoAction
dm_brin_xlog_desummarize_page(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    XLogRedoAction action = BLK_NOTFOUND;
    xl_brin_desummarize *xlrec;
    BufferTag revmap_tag, left_tag;

    xlrec = (xl_brin_desummarize *) XLogRecGetData(record);
    revmap_tag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, revmap_tag))
    {
        /* Update the revmap */
        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            ItemPointerData iptr;

            ItemPointerSetInvalid(&iptr);
            brinSetHeapBlockItemptr(*buffer, xlrec->pagesPerRange, xlrec->heapBlk, iptr);

            PageSetLSN(BufferGetPage(*buffer), lsn);
        }

        return action;
    }

    left_tag = DMRecordTag(record, 1);

    if (BUFFERTAGS_EQUAL(*tag, left_tag))
    {
        /* remove the leftover entry from the regular page */
        action = DMReadRedoBlock(record, 1, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            Page        regPg = BufferGetPage(*buffer);

            PageIndexTupleDeleteNoCompact(regPg, xlrec->regOffset);

            PageSetLSN(regPg, lsn);
        }
    }

    return action;
}

XLogRedoAction
dm_brin_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    uint8       info = XLogRecGetInfo(record) & ~XLR_INFO_MASK;

    switch (info & XLOG_BRIN_OPMASK)
    {
        case XLOG_BRIN_CREATE_INDEX:
            return dm_brin_xlog_createidx(record, tag, buffer);

        case XLOG_BRIN_INSERT:
            return dm_brin_xlog_insert(record, tag, buffer);

        case XLOG_BRIN_UPDATE:
            return dm_brin_xlog_update(record, tag, buffer);

        case XLOG_BRIN_SAMEPAGE_UPDATE:
            return dm_brin_xlog_samepage_update(record, tag, buffer);

        case XLOG_BRIN_REVMAP_EXTEND:
            return dm_brin_xlog_revmap_extend(record, tag, buffer);

        case XLOG_BRIN_DESUMMARIZE:
            return dm_brin_xlog_desummarize_page(record, tag, buffer);

        default:
            elog(ERROR, "dm_brin_idx_redo: unknown op code %u", info);
    }

    return BLK_NOTFOUND;
}

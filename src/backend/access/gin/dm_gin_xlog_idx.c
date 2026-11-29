/* Target-page redo adapted from OpenAurora gin_xlog_idx.c.
 * Included here to share PG14 resource-manager page primitives. */
#include "access/dm_page_redo.h"

static XLogRedoAction
dm_gin_redo_create_ptree(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    ginxlogCreatePostingTree *data = (ginxlogCreatePostingTree *) XLogRecGetData(record);
    char       *ptr;
    Page        page;
    BufferTag   tag0;

    tag0 = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, tag0))
    {
        DMInitRedoBlock(record, 0, buffer);
        page = (Page) BufferGetPage(*buffer);

        GinInitBuffer(*buffer, GIN_DATA | GIN_LEAF | GIN_COMPRESSED);

        ptr = XLogRecGetData(record) + sizeof(ginxlogCreatePostingTree);

        /* Place page data */
        memcpy(GinDataLeafPageGetPostingList(page), ptr, data->size);

        GinDataPageSetDataSize(page, data->size);

        PageSetLSN(page, lsn);
        return BLK_NEEDS_REDO;
    }

    return BLK_NOTFOUND;
}

static XLogRedoAction
dm_gin_redo_clear_incomplete_split(XLogReaderState *record, uint8 block_id, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    Page        page;
    XLogRedoAction action;

    action = DMReadRedoBlock(record, block_id, buffer);

    if (action == BLK_NEEDS_REDO)
    {
        page = (Page) BufferGetPage(*buffer);
        GinPageGetOpaque(page)->flags &= ~GIN_INCOMPLETE_SPLIT;

        PageSetLSN(page, lsn);
    }

    return action;
}

static XLogRedoAction
dm_gin_redo_insert(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    ginxlogInsert *data = (ginxlogInsert *) XLogRecGetData(record);
    BlockNumber rightChildBlkno = InvalidBlockNumber;
    bool        isLeaf = (data->flags & GIN_INSERT_ISLEAF) != 0;
    XLogRedoAction action = BLK_NOTFOUND;
    BufferTag   incomp_tag, payload_tag;

    /*
     * First clear incomplete-split flag on child page if this finishes a
     * split.
     */
    if (!isLeaf)
    {
        char       *payload = XLogRecGetData(record) + sizeof(ginxlogInsert);
        payload += sizeof(BlockIdData);
        rightChildBlkno = BlockIdGetBlockNumber((BlockId) payload);

        incomp_tag = DMRecordTag(record, 1);

        if (BUFFERTAGS_EQUAL(*tag, incomp_tag))
            return dm_gin_redo_clear_incomplete_split(record, 1, buffer);
    }

    payload_tag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, payload_tag))
    {
        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            Page        page = BufferGetPage(*buffer);
            Size        len;
            char       *payload = XLogRecGetBlockData(record, 0, &len);

            /* How to insert the payload is tree-type specific */
            if (data->flags & GIN_INSERT_ISDATA)
            {
                Assert(GinPageIsData(page));
                ginRedoInsertData(*buffer, isLeaf, rightChildBlkno, payload);
            }
            else
            {
                Assert(!GinPageIsData(page));
                ginRedoInsertEntry(*buffer, isLeaf, rightChildBlkno, payload);
            }

            PageSetLSN(page, lsn);
        }
    }

    return action;
}

static XLogRedoAction
dm_gin_redo_split(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    ginxlogSplit *data = (ginxlogSplit *) XLogRecGetData(record);
    bool        isLeaf = (data->flags & GIN_INSERT_ISLEAF) != 0;
    bool        isRoot = (data->flags & GIN_SPLIT_ROOT) != 0;
    XLogRedoAction action = BLK_NOTFOUND;
    BufferTag   incom_tag, ltag, rtag, root_tag;

    /*
     * First clear incomplete-split flag on child page if this finishes a
     * split
     */
    if (!isLeaf)
    {
        incom_tag = DMRecordTag(record, 3);

        if (BUFFERTAGS_EQUAL(*tag, incom_tag))
            return  dm_gin_redo_clear_incomplete_split(record, 3, buffer);
    }

    ltag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, ltag))
    {
        action = DMReadRedoBlock(record, 0, buffer);

        return action;
    }

    rtag = DMRecordTag(record, 1);

    if (BUFFERTAGS_EQUAL(*tag, rtag))
    {
        action = DMReadRedoBlock(record, 1, buffer);

        return action;
    }

    if (isRoot)
    {
        root_tag = DMRecordTag(record, 2);

        if (BUFFERTAGS_EQUAL(*tag, root_tag))
            action = DMReadRedoBlock(record, 2, buffer);
    }

    return action;
}

static XLogRedoAction
dm_gin_redo_vacuum_page(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    BufferTag vacuum_tag;
    XLogRedoAction action = BLK_NOTFOUND;

    vacuum_tag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, vacuum_tag))
        action = DMReadRedoBlock(record, 0, buffer);

    return action;
}

static XLogRedoAction
dm_gin_redo_vacuum_data_leaf_page(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    XLogRedoAction action = BLK_NOTFOUND;
    BufferTag vacuum_tag;

    vacuum_tag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, vacuum_tag))
    {
        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            Page        page = BufferGetPage(*buffer);
            Size        len;
            ginxlogVacuumDataLeafPage *xlrec;

            xlrec = (ginxlogVacuumDataLeafPage *) XLogRecGetBlockData(record, 0, &len);

            Assert(GinPageIsLeaf(page));
            Assert(GinPageIsData(page));

            ginRedoRecompress(page, &xlrec->data);
            PageSetLSN(page, lsn);
        }
    }

    return action;
}

static XLogRedoAction
dm_gin_redo_delete_page(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    ginxlogDeletePage *data = (ginxlogDeletePage *) XLogRecGetData(record);
    XLogRedoAction    action = BLK_NOTFOUND;
    Page        page;
    BufferTag   ltag, dtag, ptag;

    ltag = DMRecordTag(record, 2);

    if (BUFFERTAGS_EQUAL(*tag, ltag))
    {
        action = DMReadRedoBlock(record, 2, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            page = BufferGetPage(*buffer);
            Assert(GinPageIsData(page));
            GinPageGetOpaque(page)->rightlink = data->rightLink;
            PageSetLSN(page, lsn);
        }

        return action;
    }

    dtag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, dtag))
    {
        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            page = BufferGetPage(*buffer);
            Assert(GinPageIsData(page));
            GinPageSetDeleted(page);
            GinPageSetDeleteXid(page, data->deleteXid);
            PageSetLSN(page, lsn);
        }

        return action;
    }

    ptag = DMRecordTag(record, 1);

    if (BUFFERTAGS_EQUAL(*tag, ptag))
    {
        action = DMReadRedoBlock(record, 1, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            page = BufferGetPage(*buffer);
            Assert(GinPageIsData(page));
            Assert(!GinPageIsLeaf(page));
            GinPageDeletePostingItem(page, data->parentOffset);
            PageSetLSN(page, lsn);
        }
    }

    return action;
}

static XLogRedoAction
dm_gin_redo_update_metapage(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    ginxlogUpdateMeta *data = (ginxlogUpdateMeta *) XLogRecGetData(record);
    XLogRedoAction    action = BLK_NOTFOUND;
    Page        metapage;
    BufferTag   meta_tag;

    meta_tag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, meta_tag))
    {
        /*
         * Restore the metapage. This is essentially the same as a full-page
         * image, so restore the metapage unconditionally without looking at the
         * LSN, to avoid torn page hazards.
         */
        DMInitRedoBlock(record, 0, buffer);
        Assert(BufferGetBlockNumber(*buffer) == GIN_METAPAGE_BLKNO);
        metapage = BufferGetPage(*buffer);

        GinInitMetabuffer(*buffer);
        memcpy(GinPageGetMeta(metapage), &data->metadata, sizeof(GinMetaPageData));
        PageSetLSN(metapage, lsn);

        return BLK_NEEDS_REDO;
    }

    if (data->ntuples > 0)
    {
        BufferTag tail_tag;
        tail_tag = DMRecordTag(record, 1);

        if (BUFFERTAGS_EQUAL(*tag, tail_tag))
        {
            /*
             * insert into tail page
             */
            action = DMReadRedoBlock(record, 1, buffer);

            if (action == BLK_NEEDS_REDO)
            {
                Page        page = BufferGetPage(*buffer);
                OffsetNumber off;
                int         i;
                Size        tupsize;
                char       *payload;
                IndexTuple  tuples;
                Size        totaltupsize;

                payload = XLogRecGetBlockData(record, 1, &totaltupsize);
                tuples = (IndexTuple) payload;

                if (PageIsEmpty(page))
                    off = FirstOffsetNumber;
                else
                    off = OffsetNumberNext(PageGetMaxOffsetNumber(page));

                for (i = 0; i < data->ntuples; i++)
                {
                    tupsize = IndexTupleSize(tuples);

                    if (PageAddItem(page, (Item) tuples, tupsize, off,
                                    false, false) == InvalidOffsetNumber)
                    {

                        elog(ERROR, "failed to add item to index page");
                    }

                    tuples = (IndexTuple)(((char *) tuples) + tupsize);

                    off++;
                }

                Assert(payload + totaltupsize == (char *) tuples);

                /*
                 * Increase counter of heap tuples
                 */
                GinPageGetOpaque(page)->maxoff++;

                PageSetLSN(page, lsn);
            }
        }
    }
    else if (data->prevTail != InvalidBlockNumber)
    {
        BufferTag tail_tag;
        tail_tag = DMRecordTag(record, 1);

        if (BUFFERTAGS_EQUAL(*tag, tail_tag))
        {
            /*
             * New tail
             */
            action = DMReadRedoBlock(record, 1, buffer);

            if (action == BLK_NEEDS_REDO)
            {
                Page        page = BufferGetPage(*buffer);

                GinPageGetOpaque(page)->rightlink = data->newRightlink;

                PageSetLSN(page, lsn);
            }
        }
    }

    return action;
}

static XLogRedoAction
dm_gin_redo_insert_list_page(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    ginxlogInsertListPage *data = (ginxlogInsertListPage *) XLogRecGetData(record);
    Page        page;
    OffsetNumber l,
            off = FirstOffsetNumber;
    int         i,
            tupsize;
    char       *payload;
    IndexTuple  tuples;
    Size        totaltupsize;
    BufferTag   insert_tag;

    insert_tag = DMRecordTag(record, 0);

    if (!BUFFERTAGS_EQUAL(*tag, insert_tag))
        return BLK_NOTFOUND;

    DMInitRedoBlock(record, 0, buffer);
    page = BufferGetPage(*buffer);

    GinInitBuffer(*buffer, GIN_LIST);
    GinPageGetOpaque(page)->rightlink = data->rightlink;

    if (data->rightlink == InvalidBlockNumber)
    {
        /* tail of sublist */
        GinPageSetFullRow(page);
        GinPageGetOpaque(page)->maxoff = 1;
    }
    else
        GinPageGetOpaque(page)->maxoff = 0;

    payload = XLogRecGetBlockData(record, 0, &totaltupsize);

    tuples = (IndexTuple) payload;

    for (i = 0; i < data->ntuples; i++)
    {
        tupsize = IndexTupleSize(tuples);

        l = PageAddItem(page, (Item) tuples, tupsize, off, false, false);

        if (l == InvalidOffsetNumber)
        {

            elog(ERROR, "failed to add item to index page");
        }

        tuples = (IndexTuple)(((char *) tuples) + tupsize);
        off++;
    }

    Assert((char *) tuples == payload + totaltupsize);

    PageSetLSN(page, lsn);

    return BLK_NEEDS_REDO;
}

static XLogRedoAction
dm_gin_redo_delete_list_pages(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    ginxlogDeleteListPages *data = (ginxlogDeleteListPages *) XLogRecGetData(record);
    Page        metapage;
    uint8           i;
    BufferTag   meta_tag, del_tag;

    meta_tag = DMRecordTag(record, 0);

    if (BUFFERTAGS_EQUAL(*tag, meta_tag))
    {
        DMInitRedoBlock(record, 0, buffer);
        Assert(BufferGetBlockNumber(*buffer) == GIN_METAPAGE_BLKNO);
        metapage = BufferGetPage(*buffer);

        GinInitMetabuffer(*buffer);

        memcpy(GinPageGetMeta(metapage), &data->metadata, sizeof(GinMetaPageData));
        PageSetLSN(metapage, lsn);

        return BLK_NEEDS_REDO;
    }

    /*
     * In normal operation, shiftList() takes exclusive lock on all the
     * pages-to-be-deleted simultaneously.  During replay, however, it should
     * be all right to lock them one at a time.  This is dependent on the fact
     * that we are deleting pages from the head of the list, and that readers
     * share-lock the next page before releasing the one they are on. So we
     * cannot get past a reader that is on, or due to visit, any page we are
     * going to delete.  New incoming readers will block behind our metapage
     * lock and then see a fully updated page list.
     *
     * No full-page images are taken of the deleted pages. Instead, they are
     * re-initialized as empty, deleted pages. Their right-links don't need to
     * be preserved, because no new readers can see the pages, as explained
     * above.
     */
    for (i = 0; i < data->ndeleted; i++)
    {
        uint8       block_id = i + 1;
        Page        page;

        del_tag = DMRecordTag(record, block_id);

        if (!BUFFERTAGS_EQUAL(*tag, del_tag))
            continue;

        DMInitRedoBlock(record, block_id, buffer);
        page = BufferGetPage(*buffer);
        GinInitBuffer(*buffer, GIN_DELETED);

        PageSetLSN(page, lsn);

        return BLK_NEEDS_REDO;
    }

    return BLK_NOTFOUND;
}

XLogRedoAction
dm_gin_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    uint8       info = XLogRecGetInfo(record) & ~XLR_INFO_MASK;
    XLogRedoAction action = BLK_NOTFOUND;

    switch (info)
    {

        case XLOG_GIN_CREATE_PTREE:
        {
            action = dm_gin_redo_create_ptree(record, tag, buffer);
            break;
        }

        case XLOG_GIN_INSERT:
        {
            action = dm_gin_redo_insert(record, tag, buffer);
            break;
        }

        case XLOG_GIN_SPLIT:
        {
            action = dm_gin_redo_split(record, tag, buffer);
            break;
        }

        case XLOG_GIN_VACUUM_PAGE:
        {
            action = dm_gin_redo_vacuum_page(record, tag, buffer);
            break;
        }

        case XLOG_GIN_VACUUM_DATA_LEAF_PAGE:
        {
            action = dm_gin_redo_vacuum_data_leaf_page(record, tag, buffer);
            break;
        }

        case XLOG_GIN_DELETE_PAGE:
        {
            action = dm_gin_redo_delete_page(record, tag, buffer);
            break;
        }

        case XLOG_GIN_UPDATE_META_PAGE:
        {
            action = dm_gin_redo_update_metapage(record, tag, buffer);
            break;
        }

        case XLOG_GIN_INSERT_LISTPAGE:
        {
            action = dm_gin_redo_insert_list_page(record, tag, buffer);
            break;
        }

        case XLOG_GIN_DELETE_LISTPAGE:
        {
            action = dm_gin_redo_delete_list_pages(record, tag, buffer);
            break;
        }

        default:
            elog(ERROR, "dm_gin_idx_redo: unknown op code %u", info);
            break;
    }

    return action;
}

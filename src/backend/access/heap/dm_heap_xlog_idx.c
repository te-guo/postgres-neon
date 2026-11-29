/* Target-page redo adapted from OpenAurora heap_xlog_idx.c.
 * Included here to share PG14 resource-manager page primitives. Neon WAL
 * preserves command IDs and combo-CID infobits during tuple reconstruction. */
#include "access/dm_page_redo.h"
#include "access/dm_vm.h"

static XLogRedoAction
dm_heap_clear_vm(XLogReaderState *record, RelFileNode *rnode,
                    BlockNumber heapBlk, Buffer *buffer, uint8 flags)
{
    Page page = BufferGetPage(*buffer);
    if (PageIsNew(page))
        return BLK_NOTFOUND;
    ((uint8 *) PageGetContents(page))[HEAPBLK_TO_MAPBYTE(heapBlk)] &=
        ~(flags << HEAPBLK_TO_OFFSET(heapBlk));
    PageSetLSN(page, record->EndRecPtr);
    return BLK_NEEDS_REDO;
}

static XLogRedoAction
dm_heap_xlog_multi_insert(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    XLogRedoAction action = BLK_NOTFOUND;
    xl_heap_multi_insert *xlrec;
    Page        page;
    union
    {
        HeapTupleHeaderData hdr;
        char        data[MaxHeapTupleSize];
    }           tbuf;
    HeapTupleHeader htup;
    uint32      newlen;
    int         i;
    bool        isinit = (XLogRecGetInfo(record) & XLOG_HEAP_INIT_PAGE) != 0;
    BufferTag   tag0, tag1;

    tag0 = DMRecordTag(record, 0);
    /*
     * Insertion doesn't overwrite MVCC data, so no conflict processing is
     * required.
     */
    xlrec = (xl_heap_multi_insert *) XLogRecGetData(record);

    INIT_BUFFERTAG(tag1, tag0.rnode, VISIBILITYMAP_FORKNUM, HEAPBLK_TO_MAPBLOCK(tag0.blockNum));

    if (BUFFERTAGS_EQUAL(tag1, *tag))
    {
        /*
         * The visibility map may need to be fixed even if the heap page is
         * already up-to-date.
         */

        if (xlrec->flags & XLH_INSERT_ALL_VISIBLE_CLEARED)
        {
            action = dm_heap_clear_vm(record, &tag0.rnode, tag0.blockNum, buffer,
                                         VISIBILITYMAP_VALID_BITS);
        }
    }

    if (BUFFERTAGS_EQUAL(tag0, *tag))
    {
        if (isinit)
        {
            DMInitRedoBlock(record, 0, buffer);

            page = BufferGetPage(*buffer);
            PageInit(page, BufferGetPageSize(*buffer), 0);
            action = BLK_NEEDS_REDO;
        }
        else
            action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            char       *tupdata;
            char       *endptr;
            Size        len;

            /* Tuples are stored as block data */
            tupdata = XLogRecGetBlockData(record, 0, &len);
            endptr = tupdata + len;

            page = (Page) BufferGetPage(*buffer);

            for (i = 0; i < xlrec->ntuples; i++)
            {
                OffsetNumber offnum;
                xl_multi_insert_tuple *xlhdr;

                /*
                 * If we're reinitializing the page, the tuples are stored in
                 * order from FirstOffsetNumber. Otherwise there's an array of
                 * offsets in the WAL record, and the tuples come after that.
                 */
                if (isinit)
                    offnum = FirstOffsetNumber + i;
                else
                    offnum = xlrec->offsets[i];

                if (PageGetMaxOffsetNumber(page) + 1 < offnum)
                {
                    elog(ERROR, "invalid max offset number, page_max_off=%ld, offnum=%d",
                         PageGetMaxOffsetNumber(page), offnum);
                }

                xlhdr = (xl_multi_insert_tuple *) SHORTALIGN(tupdata);
                tupdata = ((char *) xlhdr) + SizeOfMultiInsertTuple;

                newlen = xlhdr->datalen;
                Assert(newlen <= MaxHeapTupleSize);
                htup = &tbuf.hdr;
                MemSet((char *) htup, 0, SizeofHeapTupleHeader);
                /* PG73FORMAT: get bitmap [+ padding] [+ oid] + data */
                memcpy((char *) htup + SizeofHeapTupleHeader,
                       (char *) tupdata,
                       newlen);
                tupdata += newlen;

                newlen += SizeofHeapTupleHeader;
                htup->t_infomask2 = xlhdr->t_infomask2;
                htup->t_infomask = xlhdr->t_infomask;
                htup->t_hoff = xlhdr->t_hoff;
                HeapTupleHeaderSetXmin(htup, XLogRecGetXid(record));
                htup->t_choice.t_heap.t_field3.t_cid = xlhdr->t_cid;
                ItemPointerSetBlockNumber(&htup->t_ctid, tag0.blockNum);
                ItemPointerSetOffsetNumber(&htup->t_ctid, offnum);

                offnum = PageAddItem(page, (Item) htup, newlen, offnum, true, true);

                if (offnum == InvalidOffsetNumber)
                {
                    elog(ERROR, "failed to add tuple");
                }
            }

            if (tupdata != endptr)
            {
                elog(ERROR, "total tuple length mismatch, gap=%ld", endptr - tupdata);
            }

            PageSetLSN(page, lsn);

            if (xlrec->flags & XLH_INSERT_ALL_VISIBLE_CLEARED)
                PageClearAllVisible(page);

            /* XLH_INSERT_ALL_FROZEN_SET implies that all tuples are visible */
            if (xlrec->flags & XLH_INSERT_ALL_FROZEN_SET)
                PageSetAllVisible(page);
            }
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_insert(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;

    xl_heap_insert *xlrec = (xl_heap_insert *) XLogRecGetData(record);
    Page        page;
    union
    {
        HeapTupleHeaderData hdr;
        char        data[MaxHeapTupleSize];
    }           tbuf;
    HeapTupleHeader htup;
    xl_heap_header xlhdr;
    uint32      newlen;
    ItemPointerData target_tid;
    BufferTag   tag0, tag1;
    XLogRedoAction action = BLK_NOTFOUND;

    tag0 = DMRecordTag(record, 0);

    INIT_BUFFERTAG(tag1, tag0.rnode, VISIBILITYMAP_FORKNUM, HEAPBLK_TO_MAPBLOCK(tag0.blockNum));

    if (BUFFERTAGS_EQUAL(*tag, tag1))
    {

        /*
         * The visibility map may need to be fixed even if the heap page is
         * already up-to-date.
         */
        if (xlrec->flags & XLH_INSERT_ALL_VISIBLE_CLEARED)
        {

            action = dm_heap_clear_vm(record, &tag0.rnode, tag0.blockNum, buffer,
                                         VISIBILITYMAP_VALID_BITS);
        }
    }

    if (BUFFERTAGS_EQUAL(*tag, tag0))
    {

        ItemPointerSetBlockNumber(&target_tid, tag0.blockNum);
        ItemPointerSetOffsetNumber(&target_tid, xlrec->offnum);

        /*
         * If we inserted the first and only tuple on the page, re-initialize the
         * page from scratch.
         */
        if (XLogRecGetInfo(record) & XLOG_HEAP_INIT_PAGE)
        {
            DMInitRedoBlock(record, 0, buffer);

            page = BufferGetPage(*buffer);
            PageInit(page, BufferGetPageSize(*buffer), 0);
            action = BLK_NEEDS_REDO;
        }
        else
            action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {

            Size        datalen;
            char       *data;

            page = BufferGetPage(*buffer);

            if (PageGetMaxOffsetNumber(page) + 1 < xlrec->offnum)
            {
                elog(ERROR, "invalid max offset number: page_max_off=%ld, offnum=%d",
                     PageGetMaxOffsetNumber(page), xlrec->offnum);
            }

            data = XLogRecGetBlockData(record, 0, &datalen);

            newlen = datalen - SizeOfHeapHeader;
            Assert(datalen > SizeOfHeapHeader && newlen <= MaxHeapTupleSize);
            memcpy((char *) &xlhdr, data, SizeOfHeapHeader);
            data += SizeOfHeapHeader;

            htup = &tbuf.hdr;
            MemSet((char *) htup, 0, SizeofHeapTupleHeader);
            /* PG73FORMAT: get bitmap [+ padding] [+ oid] + data */
            memcpy((char *) htup + SizeofHeapTupleHeader,
                   data,
                   newlen);
            newlen += SizeofHeapTupleHeader;
            htup->t_infomask2 = xlhdr.t_infomask2;
            htup->t_infomask = xlhdr.t_infomask;
            htup->t_hoff = xlhdr.t_hoff;
            HeapTupleHeaderSetXmin(htup, XLogRecGetXid(record));
            htup->t_choice.t_heap.t_field3.t_cid = xlhdr.t_cid;
            htup->t_ctid = target_tid;

            if (PageAddItem(page, (Item) htup, newlen, xlrec->offnum,
                            true, true) == InvalidOffsetNumber)
            {
                elog(ERROR, "failed to add tuple");
            }

            PageSetLSN(page, lsn);

            if (xlrec->flags & XLH_INSERT_ALL_VISIBLE_CLEARED)
                PageClearAllVisible(page);

            /* XLH_INSERT_ALL_FROZEN_SET implies that all tuples are visible */
            if (xlrec->flags & XLH_INSERT_ALL_FROZEN_SET)
                PageSetAllVisible(page);

        }
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_delete(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    xl_heap_delete *xlrec = (xl_heap_delete *) XLogRecGetData(record);
    Page        page;
    ItemId      lp = NULL;
    HeapTupleHeader htup;
    ItemPointerData target_tid;
    BufferTag tag0, tag1;

    XLogRedoAction action = BLK_NOTFOUND;

    tag0 = DMRecordTag(record, 0);
    INIT_BUFFERTAG(tag1, tag0.rnode, VISIBILITYMAP_FORKNUM, HEAPBLK_TO_MAPBLOCK(tag0.blockNum));

    if (BUFFERTAGS_EQUAL(*tag, tag1))
    {
        /*
         * The visibility map may need to be fixed even if the heap page is
         * already up-to-date.
         */
        if (xlrec->flags & XLH_DELETE_ALL_VISIBLE_CLEARED)
        {
            action = dm_heap_clear_vm(record, &tag0.rnode, tag0.blockNum, buffer,
                                         VISIBILITYMAP_VALID_BITS);
        }

        return action;
    }

    if (BUFFERTAGS_EQUAL(*tag, tag0))
    {
        ItemPointerSetBlockNumber(&target_tid, tag0.blockNum);
        ItemPointerSetOffsetNumber(&target_tid, xlrec->offnum);

        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            page = BufferGetPage(*buffer);

            if (PageGetMaxOffsetNumber(page) >= xlrec->offnum)
                lp = PageGetItemId(page, xlrec->offnum);

            if (PageGetMaxOffsetNumber(page) < xlrec->offnum || !lp || !ItemIdIsNormal(lp))
            {
                elog(ERROR, "invalid lp: page_max_off=%ld, offnum=%d, lp=%d",
                     PageGetMaxOffsetNumber(page), xlrec->offnum, (lp ? lp->lp_flags : 0));
            }

            htup = (HeapTupleHeader) PageGetItem(page, lp);

            htup->t_infomask &= ~(HEAP_XMAX_BITS | HEAP_MOVED);
            htup->t_infomask2 &= ~HEAP_KEYS_UPDATED;
            HeapTupleHeaderClearHotUpdated(htup);
            fix_infomask_from_infobits(xlrec->infobits_set,
                                       &htup->t_infomask, &htup->t_infomask2);

            if (!(xlrec->flags & XLH_DELETE_IS_SUPER))
                HeapTupleHeaderSetXmax(htup, xlrec->xmax);
            else
                HeapTupleHeaderSetXmin(htup, InvalidTransactionId);

            htup->t_choice.t_heap.t_field3.t_cid = xlrec->t_cid;

            /* Mark the page as a candidate for pruning */
            PageSetPrunable(page, XLogRecGetXid(record));

            if (xlrec->flags & XLH_DELETE_ALL_VISIBLE_CLEARED)
                PageClearAllVisible(page);

            /* Make sure t_ctid is set correctly */
            if (xlrec->flags & XLH_DELETE_IS_PARTITION_MOVE)
                HeapTupleHeaderSetMovedPartitions(htup);
            else
                htup->t_ctid = target_tid;

            PageSetLSN(page, lsn);
        }
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_update(XLogReaderState *record, BufferTag *tag, Buffer *buffer, bool hotupdate)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    XLogRecPtr  orig_old_lsn = InvalidXLogRecPtr;
    xl_heap_update *xlrec = (xl_heap_update *) XLogRecGetData(record);
    BlockNumber oldblk;
    BlockNumber newblk;
    ItemPointerData newtid;
    Page        page;
    OffsetNumber offnum;
    ItemId      lp = NULL;
    HeapTupleData oldtup;
    HeapTupleHeader htup;
    uint16      prefixlen = 0,
            suffixlen = 0;
    char       *newp;
    union
    {
        HeapTupleHeaderData hdr;
        char        data[MaxHeapTupleSize];
    }           tbuf;
    xl_heap_header xlhdr;
    uint32      newlen;
    XLogRedoAction action = BLK_NOTFOUND;
    BufferTag   tag0, tag1, tag2, tag3;
    BufferTag   *old_tag = NULL,
            *new_tag = NULL,
            *old_vm_tag = NULL,
            *new_vm_tag = NULL;

    /* initialize to keep the compiler quiet */
    oldtup.t_data = NULL;
    oldtup.t_len = 0;

    tag0 = DMRecordTag(record, 0);
    newblk = tag0.blockNum;
    new_tag = &tag0;

    CLEAR_BUFFERTAG(tag1);

    if (XLogRecHasBlockRef(record, 1))
    {
        /* HOT updates are never done across pages */
        Assert(!hotupdate);
        tag1 = DMRecordTag(record, 1);
        oldblk = tag1.blockNum;
        old_tag = &tag1;
    }
    else
    {
        oldblk = newblk;
        old_tag = &tag0;
    }

    if (oldblk != newblk)
    {
        if (xlrec->flags & XLH_UPDATE_OLD_ALL_VISIBLE_CLEARED)
        {
            INIT_BUFFERTAG(tag3, tag1.rnode, VISIBILITYMAP_FORKNUM,
                           HEAPBLK_TO_MAPBLOCK(tag1.blockNum));

            old_vm_tag = &tag3;
        }

        if (xlrec->flags & XLH_UPDATE_NEW_ALL_VISIBLE_CLEARED)
        {
            INIT_BUFFERTAG(tag2, tag0.rnode, VISIBILITYMAP_FORKNUM,
                           HEAPBLK_TO_MAPBLOCK(tag0.blockNum));
            new_vm_tag = &tag2;
        }
    }
    else
    {
        if (xlrec->flags & XLH_UPDATE_OLD_ALL_VISIBLE_CLEARED)
        {
            INIT_BUFFERTAG(tag2, tag0.rnode, VISIBILITYMAP_FORKNUM,
                           HEAPBLK_TO_MAPBLOCK(tag0.blockNum));
            old_vm_tag = &tag2;
        }
    }

    ItemPointerSet(&newtid, newblk, xlrec->new_offnum);

    if (old_vm_tag != NULL && BUFFERTAGS_EQUAL(*old_vm_tag, *tag))
    {
        /*
         * The visibility map may need to be fixed even if the heap page is
         * already up-to-date.
         */
        if ((xlrec->flags & XLH_UPDATE_OLD_ALL_VISIBLE_CLEARED))
        {
            action = dm_heap_clear_vm(record, &old_tag->rnode, old_tag->blockNum,
                                         buffer, VISIBILITYMAP_VALID_BITS);
        }
    }

    if (new_vm_tag != NULL && BUFFERTAGS_EQUAL(*new_vm_tag, *tag))
    {
        /*
         * The visibility map may need to be fixed even if the heap page is
         * already up-to-date.
         */
        if (xlrec->flags & XLH_UPDATE_NEW_ALL_VISIBLE_CLEARED)
        {
            action = dm_heap_clear_vm(record, &new_tag->rnode, new_tag->blockNum,
                                         buffer, VISIBILITYMAP_VALID_BITS);
        }
    }

    if (BUFFERTAGS_EQUAL(*tag, *old_tag))
    {
        /*
         * In normal operation, it is important to lock the two pages in
         * page-number order, to avoid possible deadlocks against other update
         * operations going the other way.  However, during WAL replay there can
         * be no other update happening, so we don't need to worry about that. But
         * we *do* need to worry that we don't expose an inconsistent state to Hot
         * Standby queries --- so the original page can't be unlocked before we've
         * added the new tuple to the new page.
         */

        /* Deal with old tuple version */
        action = DMReadRedoBlock(record, (oldblk == newblk) ? 0 : 1, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            page = BufferGetPage(*buffer);
            offnum = xlrec->old_offnum;
            orig_old_lsn = PageGetLSN(page);

            if (PageGetMaxOffsetNumber(page) >= offnum)
                lp = PageGetItemId(page, offnum);

            if (PageGetMaxOffsetNumber(page) < offnum || !lp || !ItemIdIsNormal(lp))
            {
                elog(ERROR, "invalid lp: page_max_off=%ld, offnum=%d, lp=%d",
                     PageGetMaxOffsetNumber(page), offnum, (lp ? lp->lp_flags : 0));
            }

            htup = (HeapTupleHeader) PageGetItem(page, lp);

            oldtup.t_data = htup;
            oldtup.t_len = ItemIdGetLength(lp);

            htup->t_infomask &= ~(HEAP_XMAX_BITS | HEAP_MOVED);
            htup->t_infomask2 &= ~HEAP_KEYS_UPDATED;

            if (hotupdate)
                HeapTupleHeaderSetHotUpdated(htup);
            else
                HeapTupleHeaderClearHotUpdated(htup);

            fix_infomask_from_infobits(xlrec->old_infobits_set, &htup->t_infomask,
                                       &htup->t_infomask2);
            HeapTupleHeaderSetXmax(htup, xlrec->old_xmax);
            htup->t_choice.t_heap.t_field3.t_cid = xlrec->t_cid;
            /* Set forward chain link in t_ctid */
            htup->t_ctid = newtid;

            /* Mark the page as a candidate for pruning */
            PageSetPrunable(page, XLogRecGetXid(record));

            if (xlrec->flags & XLH_UPDATE_OLD_ALL_VISIBLE_CLEARED)
                PageClearAllVisible(page);

            PageSetLSN(page, lsn);
        }

    }

    /* Maybe old and new tuple all in the same page  */
    if (BUFFERTAGS_EQUAL(*tag, *new_tag))
    {
        /*
         * Read the page the new tuple goes into, if different from old.
         */
        if (oldblk != newblk)
        {
            if (XLogRecGetInfo(record) & XLOG_HEAP_INIT_PAGE)
            {
                DMInitRedoBlock(record, 0, buffer);

                page = (Page) BufferGetPage(*buffer);
                PageInit(page, BufferGetPageSize(*buffer), 0);
                action = BLK_NEEDS_REDO;
            }
            else
                action = DMReadRedoBlock(record, 0, buffer);
        }

        /* Deal with new tuple */
        if (action == BLK_NEEDS_REDO)
        {
            char       *recdata;
            char       *recdata_end;
            Size        datalen;
            Size        tuplen;

            recdata = XLogRecGetBlockData(record, 0, &datalen);
            recdata_end = recdata + datalen;

            page = BufferGetPage(*buffer);

            offnum = xlrec->new_offnum;

            if (PageGetMaxOffsetNumber(page) + 1 < offnum)
            {
                elog(LOG, "Original old page lsn is %lX", orig_old_lsn);

                elog(ERROR, "invalid max offset number: page_max_off=%ld, offnum=%d",
                     PageGetMaxOffsetNumber(page), offnum);
            }

            if (xlrec->flags & XLH_UPDATE_PREFIX_FROM_OLD)
            {
                /* pageTag->blockNum must equal oldblk, see function log_heap_update */
                Assert(newblk == oldblk);
                memcpy(&prefixlen, recdata, sizeof(uint16));
                recdata += sizeof(uint16);
            }

            if (xlrec->flags & XLH_UPDATE_SUFFIX_FROM_OLD)
            {
                /* pageTag->blockNum must equal oldblk, see function log_heap_update */
                Assert(newblk == oldblk);
                memcpy(&suffixlen, recdata, sizeof(uint16));
                recdata += sizeof(uint16);
            }

            memcpy((char *) &xlhdr, recdata, SizeOfHeapHeader);
            recdata += SizeOfHeapHeader;

            tuplen = recdata_end - recdata;
            Assert(tuplen <= MaxHeapTupleSize);

            htup = &tbuf.hdr;
            MemSet((char *) htup, 0, SizeofHeapTupleHeader);

            /*
             * Reconstruct the new tuple using the prefix and/or suffix from the
             * old tuple, and the data stored in the WAL record.
             */
            newp = (char *) htup + SizeofHeapTupleHeader;

            if (prefixlen > 0)
            {
                int         len;

                /* copy bitmap [+ padding] [+ oid] from WAL record */
                len = xlhdr.t_hoff - SizeofHeapTupleHeader;
                memcpy(newp, recdata, len);
                recdata += len;
                newp += len;

                if (!oldtup.t_data)
                {
                    elog(LOG, "Original old page lsn is %lX", orig_old_lsn);
                    elog(ERROR, "Old tuple data is null");
                }

                /* copy prefix from old tuple */
                memcpy(newp, (char *) oldtup.t_data + oldtup.t_data->t_hoff, prefixlen);
                newp += prefixlen;

                /* copy new tuple data from WAL record */
                len = tuplen - (xlhdr.t_hoff - SizeofHeapTupleHeader);
                memcpy(newp, recdata, len);
                recdata += len;
                newp += len;
            }
            else
            {
                /*
                 * copy bitmap [+ padding] [+ oid] + data from record, all in one
                 * go
                 */
                memcpy(newp, recdata, tuplen);
                recdata += tuplen;
                newp += tuplen;
            }

            if (recdata != recdata_end)
            {
                elog(LOG, "Original old page lsn is %lX", orig_old_lsn);
                elog(ERROR, "Failed to decode tuple");
            }

            /* copy suffix from old tuple */
            if (suffixlen > 0)
            {
                if (!oldtup.t_data)
                {
                    elog(LOG, "Original old page lsn is %lX", orig_old_lsn);
                    elog(ERROR, "Old tuple data is null");
                }

                memcpy(newp, (char *) oldtup.t_data + oldtup.t_len - suffixlen, suffixlen);
            }

            newlen = SizeofHeapTupleHeader + tuplen + prefixlen + suffixlen;
            htup->t_infomask2 = xlhdr.t_infomask2;
            htup->t_infomask = xlhdr.t_infomask;
            htup->t_hoff = xlhdr.t_hoff;

            HeapTupleHeaderSetXmin(htup, XLogRecGetXid(record));
            htup->t_choice.t_heap.t_field3.t_cid = xlhdr.t_cid;
            HeapTupleHeaderSetXmax(htup, xlrec->new_xmax);
            /* Make sure there is no forward chain link in t_ctid */
            htup->t_ctid = newtid;

            offnum = PageAddItem(page, (Item) htup, newlen, offnum, true, true);

            if (offnum == InvalidOffsetNumber)
            {
                elog(LOG, "Original old page lsn is %lX", orig_old_lsn);
                elog(ERROR, "failed to add tuple");
            }

            if (xlrec->flags & XLH_UPDATE_NEW_ALL_VISIBLE_CLEARED)
                PageClearAllVisible(page);

            PageSetLSN(page, lsn);
        }
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_confirm(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    xl_heap_confirm *xlrec = (xl_heap_confirm *) XLogRecGetData(record);
    XLogRedoAction action = BLK_NOTFOUND;
    Page        page;
    OffsetNumber offnum;
    ItemId      lp = NULL;
    HeapTupleHeader htup;
    BufferTag tag0;

    tag0 = DMRecordTag(record, 0);

    if (!BUFFERTAGS_EQUAL(*tag, tag0))
        return action;

    action = DMReadRedoBlock(record, 0, buffer);

    if (action == BLK_NEEDS_REDO)
    {
        page = BufferGetPage(*buffer);

        offnum = xlrec->offnum;

        if (PageGetMaxOffsetNumber(page) >= offnum)
            lp = PageGetItemId(page, offnum);

        if (PageGetMaxOffsetNumber(page) < offnum || !lp || !ItemIdIsNormal(lp))
        {
            elog(ERROR, "invalid lp: page_max_off=%ld, offnum=%d, lp=%d",
                 PageGetMaxOffsetNumber(page), offnum, (lp ? lp->lp_flags : 0));
        }

        htup = (HeapTupleHeader) PageGetItem(page, lp);

        /*
         * Confirm tuple as actually inserted
         */
        ItemPointerSet(&htup->t_ctid, BufferGetBlockNumber(*buffer), offnum);

        PageSetLSN(page, lsn);
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_lock(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    xl_heap_lock *xlrec = (xl_heap_lock *) XLogRecGetData(record);
    XLogRedoAction action = BLK_NOTFOUND;
    Page        page;
    OffsetNumber offnum;
    ItemId      lp = NULL;
    HeapTupleHeader htup;
    BufferTag   tag0, tag1;

    tag0 = DMRecordTag(record, 0);
    INIT_BUFFERTAG(tag1, tag0.rnode, VISIBILITYMAP_FORKNUM, HEAPBLK_TO_MAPBLOCK(tag0.blockNum));

    if (BUFFERTAGS_EQUAL(*tag, tag1))
    {
        if (xlrec->flags & XLH_LOCK_ALL_FROZEN_CLEARED)
        {
            action = dm_heap_clear_vm(record, &tag0.rnode, tag0.blockNum, buffer,
                                         VISIBILITYMAP_ALL_FROZEN);
        }
    }

    if (BUFFERTAGS_EQUAL(*tag, tag0))
    {
        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            page = (Page) BufferGetPage(*buffer);

            offnum = xlrec->offnum;

            if (PageGetMaxOffsetNumber(page) >= offnum)
                lp = PageGetItemId(page, offnum);

            if (PageGetMaxOffsetNumber(page) < offnum || !lp || !ItemIdIsNormal(lp))
            {
                elog(ERROR, "invalid lp: page_max_off=%ld, offnum=%d, lp=%d",
                     PageGetMaxOffsetNumber(page), offnum, (lp ? lp->lp_flags : 0));
            }

            htup = (HeapTupleHeader) PageGetItem(page, lp);

            htup->t_infomask &= ~(HEAP_XMAX_BITS | HEAP_MOVED);
            htup->t_infomask2 &= ~HEAP_KEYS_UPDATED;
            fix_infomask_from_infobits(xlrec->infobits_set, &htup->t_infomask,
                                       &htup->t_infomask2);

            /*
             * Clear relevant update flags, but only if the modified infomask says
             * there's no update.
             */
            if (HEAP_XMAX_IS_LOCKED_ONLY(htup->t_infomask))
            {
                HeapTupleHeaderClearHotUpdated(htup);
                /* Make sure there is no forward chain link in t_ctid */
                ItemPointerSet(&htup->t_ctid,
                               BufferGetBlockNumber(*buffer),
                               offnum);
            }

            HeapTupleHeaderSetXmax(htup, xlrec->locking_xid);
            htup->t_choice.t_heap.t_field3.t_cid = xlrec->t_cid;
            PageSetLSN(page, lsn);
        }
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_inplace(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    xl_heap_inplace *xlrec = (xl_heap_inplace *) XLogRecGetData(record);
    XLogRedoAction action = BLK_NOTFOUND;
    Page        page;
    OffsetNumber offnum;
    ItemId      lp = NULL;
    HeapTupleHeader htup;
    uint32      oldlen;
    Size        newlen;
    BufferTag   tag0;

    tag0 = DMRecordTag(record, 0);

    if (!BUFFERTAGS_EQUAL(*tag, tag0))
        return action;

    action = DMReadRedoBlock(record, 0, buffer);

    if (action == BLK_NEEDS_REDO)
    {
        char       *newtup = XLogRecGetBlockData(record, 0, &newlen);

        page = BufferGetPage(*buffer);

        offnum = xlrec->offnum;

        if (PageGetMaxOffsetNumber(page) >= offnum)
            lp = PageGetItemId(page, offnum);

        if (PageGetMaxOffsetNumber(page) < offnum || !lp || !ItemIdIsNormal(lp))
        {
            elog(ERROR, "invalid lp: page_max_off=%ld, offnum=%d, lp=%d",
                 PageGetMaxOffsetNumber(page), offnum, (lp ? lp->lp_flags : 0));
        }

        htup = (HeapTupleHeader) PageGetItem(page, lp);

        oldlen = ItemIdGetLength(lp) - htup->t_hoff;

        if (oldlen != newlen)
        {
            elog(ERROR, "wrong tuple length: oldlen=%u, newlen=%ld", oldlen, newlen);
        }

        memcpy((char *) htup + htup->t_hoff, newtup, newlen);

        PageSetLSN(page, lsn);
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_prune(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    xl_heap_prune *xlrec = (xl_heap_prune *) XLogRecGetData(record);
    XLogRedoAction action = BLK_NOTFOUND;
    BufferTag tag0;

    tag0 = DMRecordTag(record, 0);

    if (!BUFFERTAGS_EQUAL(*tag, tag0))
        return action;

    /*
     * If we have a full-page image, restore it (using a cleanup lock) and
     * we're done.
     */
    action = DMReadRedoBlock(record, 0, buffer);

    if (action == BLK_NEEDS_REDO)
    {
        Page        page = (Page) BufferGetPage(*buffer);
        OffsetNumber *end;
        OffsetNumber *redirected;
        OffsetNumber *nowdead;
        OffsetNumber *nowunused;
        int         nredirected;
        int         ndead;
        int         nunused;
        Size        datalen;

        redirected = (OffsetNumber *) XLogRecGetBlockData(record, 0, &datalen);

        nredirected = xlrec->nredirected;
        ndead = xlrec->ndead;
        end = (OffsetNumber *)((char *) redirected + datalen);
        nowdead = redirected + (nredirected * 2);
        nowunused = nowdead + ndead;
        nunused = (end - nowunused);
        Assert(nunused >= 0);

        /* Update all item pointers per the record, and repair fragmentation */
        heap_page_prune_execute(*buffer,
                                redirected, nredirected,
                                nowdead, ndead,
                                nowunused, nunused);

        /*
         * Note: we don't worry about updating the page's prunability hints.
         * At worst this will cause an extra prune cycle to occur soon.
         */

        PageSetLSN(page, lsn);
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_vacuum(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr	lsn = record->EndRecPtr;
    xl_heap_vacuum *xlrec = (xl_heap_vacuum *) XLogRecGetData(record);

    XLogRedoAction action = BLK_NOTFOUND;
    BufferTag tag0;

    tag0 = DMRecordTag(record, 0);

    if (!BUFFERTAGS_EQUAL(*tag, tag0))
    {
        return action;
    }

    /*
     * If we have a full-page image, restore it	(without using a cleanup lock)
     * and we're done.
     */
    action = DMReadRedoBlock(record, 0, buffer);
    if (action == BLK_NEEDS_REDO)
    {
        Page		page = (Page) BufferGetPage(*buffer);
        OffsetNumber *nowunused;
        Size		datalen;
        OffsetNumber *offnum;

        nowunused = (OffsetNumber *) XLogRecGetBlockData(record, 0, &datalen);

        /* Shouldn't be a record unless there's something to do */
        Assert(xlrec->nunused > 0);

        /* Update all now-unused line pointers */
        offnum = nowunused;
        for (int i = 0; i < xlrec->nunused; i++)
        {
            OffsetNumber off = *offnum++;
            ItemId		lp = PageGetItemId(page, off);

            Assert(ItemIdIsDead(lp) && !ItemIdHasStorage(lp));
            ItemIdSetUnused(lp);
        }

        /* Attempt to truncate line pointer array now */
        PageTruncateLinePointerArray(page);

        PageSetLSN(page, lsn);
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_freeze_page(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    xl_heap_freeze_page *xlrec = (xl_heap_freeze_page *) XLogRecGetData(record);
    XLogRedoAction action = BLK_NOTFOUND;
    int         ntup;
    BufferTag tag0;

    tag0 = DMRecordTag(record, 0);

    if (!BUFFERTAGS_EQUAL(*tag, tag0))
        return action;

    action = DMReadRedoBlock(record, 0, buffer);

    if (action == BLK_NEEDS_REDO)
    {
        Page        page = BufferGetPage(*buffer);
        xl_heap_freeze_tuple *tuples;

        tuples = (xl_heap_freeze_tuple *) XLogRecGetBlockData(record, 0, NULL);

        /* now execute freeze plan for each frozen tuple */
        for (ntup = 0; ntup < xlrec->ntuples; ntup++)
        {
            xl_heap_freeze_tuple *xlrec_tp;
            ItemId      lp;
            HeapTupleHeader tuple;

            xlrec_tp = &tuples[ntup];
            lp = PageGetItemId(page, xlrec_tp->offset); /* offsets are one-based */
            tuple = (HeapTupleHeader) PageGetItem(page, lp);

            heap_execute_freeze_tuple(tuple, xlrec_tp);
        }

        PageSetLSN(page, lsn);
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_visible(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{

    XLogRecPtr  lsn = record->EndRecPtr;
    xl_heap_visible *xlrec = (xl_heap_visible *) XLogRecGetData(record);
    XLogRedoAction action = BLK_NOTFOUND;
    Page        page;
    BufferTag   tag0, tag1;

    tag0 = DMRecordTag(record, 0);
    tag1 = DMRecordTag(record, 1);

    if (BUFFERTAGS_EQUAL(*tag, tag1))
    {

        /*
         * Read the heap page, if it still exists. If the heap file has dropped or
         * truncated later in recovery, we don't need to update the page, but we'd
         * better still update the visibility map.
         */
        action = DMReadRedoBlock(record, 1, buffer);

        if (action == BLK_NEEDS_REDO)
        {

            page = BufferGetPage(*buffer);
            PageSetAllVisible(page);
            /* Neon advances the heap page LSN even with WAL hints disabled. */
            PageSetLSN(page, lsn);
        }

    }

    if (BUFFERTAGS_EQUAL(*tag, tag0))
    {

        /*
         * Even if we skipped the heap page update due to the LSN interlock, it's
         * still safe to update the visibility map.  Any WAL record that clears
         * the visibility map bit does so before checking the page LSN, so any
         * bits that need to be cleared will still be cleared.
         */
        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {

            Page        vmpage = BufferGetPage(*buffer);
            uint32      map_byte = HEAPBLK_TO_MAPBYTE(tag1.blockNum);
            uint8       map_offset = HEAPBLK_TO_OFFSET(tag1.blockNum);
            uint8      *map;

            if (PageIsNew(vmpage))
                PageInit(vmpage, BLCKSZ, 0);

            /* Match heap_xlog_visible() and visibilitymap_set() on the pinned page. */
            map = (uint8 *) PageGetContents(vmpage);
            if (lsn > PageGetLSN(vmpage) &&
                xlrec->flags != ((map[map_byte] >> map_offset) & VISIBILITYMAP_VALID_BITS))
            {
                map[map_byte] |= xlrec->flags << map_offset;
                PageSetLSN(vmpage, lsn);
            }
        }
    }

    return action;
}

static XLogRedoAction
dm_heap_xlog_lock_updated(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    XLogRecPtr  lsn = record->EndRecPtr;
    XLogRedoAction action = BLK_NOTFOUND;
    xl_heap_lock_updated *xlrec;
    Page        page;
    OffsetNumber offnum;
    ItemId      lp = NULL;
    HeapTupleHeader htup;
    BufferTag   tag0, tag1;

    tag0 = DMRecordTag(record, 0);
    INIT_BUFFERTAG(tag1, tag0.rnode, VISIBILITYMAP_FORKNUM, HEAPBLK_TO_MAPBLOCK(tag0.blockNum));

    xlrec = (xl_heap_lock_updated *) XLogRecGetData(record);

    if (BUFFERTAGS_EQUAL(*tag, tag1))
    {
        /*
         * The visibility map may need to be fixed even if the heap page is
         * already up-to-date.
         */
        if (xlrec->flags & XLH_LOCK_ALL_FROZEN_CLEARED)
        {
            action = dm_heap_clear_vm(record, &tag0.rnode, tag0.blockNum, buffer,
                                         VISIBILITYMAP_ALL_FROZEN);
        }
    }

    if (BUFFERTAGS_EQUAL(*tag, tag0))
    {
        action = DMReadRedoBlock(record, 0, buffer);

        if (action == BLK_NEEDS_REDO)
        {
            page = BufferGetPage(*buffer);

            offnum = xlrec->offnum;

            if (PageGetMaxOffsetNumber(page) >= offnum)
                lp = PageGetItemId(page, offnum);

            if (PageGetMaxOffsetNumber(page) < offnum || !lp || !ItemIdIsNormal(lp))
            {
                elog(ERROR, "invalid lp: page_max_off=%ld, offnum=%d, lp=%d",
                     PageGetMaxOffsetNumber(page), offnum, (lp ? lp->lp_flags : 0));
            }

            htup = (HeapTupleHeader) PageGetItem(page, lp);

            htup->t_infomask &= ~(HEAP_XMAX_BITS | HEAP_MOVED);
            htup->t_infomask2 &= ~HEAP_KEYS_UPDATED;
            fix_infomask_from_infobits(xlrec->infobits_set, &htup->t_infomask,
                                       &htup->t_infomask2);
            HeapTupleHeaderSetXmax(htup, xlrec->xmax);

            PageSetLSN(page, lsn);
        }
    }

    return action;
}

XLogRedoAction
dm_heap_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    uint8       info = XLogRecGetInfo(record) & ~XLR_INFO_MASK;

    switch (info & XLOG_HEAP_OPMASK)
    {
        case XLOG_HEAP_INSERT:
            return dm_heap_xlog_insert(record, tag, buffer);

        case XLOG_HEAP_DELETE:
            return dm_heap_xlog_delete(record, tag, buffer);

        case XLOG_HEAP_UPDATE:
            return dm_heap_xlog_update(record, tag, buffer, false);

        case XLOG_HEAP_TRUNCATE:

            /*
             * TRUNCATE is a no-op because the actions are already logged as
             * SMGR WAL records.  TRUNCATE WAL record only exists for logical
             * decoding.
             */
            break;

        case XLOG_HEAP_HOT_UPDATE:
            return dm_heap_xlog_update(record, tag, buffer, true);

        case XLOG_HEAP_CONFIRM:
            return dm_heap_xlog_confirm(record, tag, buffer);

        case XLOG_HEAP_LOCK:
            return dm_heap_xlog_lock(record, tag, buffer);

        case XLOG_HEAP_INPLACE:
            return dm_heap_xlog_inplace(record, tag, buffer);

        default:
            elog(ERROR, "dm_heap_idx_redo: unknown op code %u", info);
            break;
    }

    return BLK_NOTFOUND;
}

XLogRedoAction
dm_heap2_idx_redo(XLogReaderState *record, BufferTag *tag, Buffer *buffer)
{
    uint8       info = XLogRecGetInfo(record) & ~XLR_INFO_MASK;

    switch (info & XLOG_HEAP_OPMASK)
    {
        case XLOG_HEAP2_PRUNE:
            return dm_heap_xlog_prune(record, tag, buffer);

        case XLOG_HEAP2_VACUUM:
            return dm_heap_xlog_vacuum(record, tag, buffer);

        case XLOG_HEAP2_FREEZE_PAGE:
            return dm_heap_xlog_freeze_page(record, tag, buffer);

        case XLOG_HEAP2_VISIBLE:
            return dm_heap_xlog_visible(record, tag, buffer);

        case XLOG_HEAP2_MULTI_INSERT:
            return dm_heap_xlog_multi_insert(record, tag, buffer);

        case XLOG_HEAP2_LOCK_UPDATED:
            return dm_heap_xlog_lock_updated(record, tag, buffer);

        case XLOG_HEAP2_NEW_CID:
            break;
        case XLOG_HEAP2_REWRITE:
            break;
        default:
            elog(ERROR, "dm_heap2_idx_redo: unknown op code %u", info);
            break;
    }

    return BLK_NOTFOUND;
}

#-------------------------------------------------------------------------
#
# Makefile--
#    Makefile for access/hash
#
# IDENTIFICATION
#    src/backend/access/hash/Makefile
#
#-------------------------------------------------------------------------

subdir = src/backend/access/hash
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global

OBJS = \
	hash.o \
	hash_xlog.o \
	hashfunc.o \
	hashinsert.o \
	hashovfl.o \
	hashpage.o \
	hashsearch.o \
	hashsort.o \
	hashutil.o \
	hashvalidate.o

include $(top_srcdir)/src/backend/common.mk

hash_xlog.o: $(srcdir)/dm_hash_xlog_idx.c $(top_srcdir)/src/include/access/dm_page_redo.h

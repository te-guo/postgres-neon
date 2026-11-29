#-------------------------------------------------------------------------
#
# Makefile--
#    Makefile for access/nbtree
#
# IDENTIFICATION
#    src/backend/access/nbtree/Makefile
#
#-------------------------------------------------------------------------

subdir = src/backend/access/nbtree
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global

OBJS = \
	nbtcompare.o \
	nbtdedup.o \
	nbtinsert.o \
	nbtpage.o \
	nbtree.o \
	nbtsearch.o \
	nbtsort.o \
	nbtsplitloc.o \
	nbtutils.o \
	nbtvalidate.o \
	nbtxlog.o

include $(top_srcdir)/src/backend/common.mk

nbtxlog.o: $(srcdir)/dm_nbtxlog_idx.c $(top_srcdir)/src/include/access/dm_page_redo.h

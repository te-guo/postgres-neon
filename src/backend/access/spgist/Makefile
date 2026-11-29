#-------------------------------------------------------------------------
#
# Makefile--
#    Makefile for access/spgist
#
# IDENTIFICATION
#    src/backend/access/spgist/Makefile
#
#-------------------------------------------------------------------------

subdir = src/backend/access/spgist
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global

OBJS = \
	spgdoinsert.o \
	spginsert.o \
	spgkdtreeproc.o \
	spgproc.o \
	spgquadtreeproc.o \
	spgscan.o \
	spgtextproc.o \
	spgutils.o \
	spgvacuum.o \
	spgvalidate.o \
	spgxlog.o

include $(top_srcdir)/src/backend/common.mk

spgxlog.o: $(srcdir)/dm_spgxlog_idx.c $(top_srcdir)/src/include/access/dm_page_redo.h

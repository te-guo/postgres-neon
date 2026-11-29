#-------------------------------------------------------------------------
#
# Makefile--
#    Makefile for access/gist
#
# IDENTIFICATION
#    src/backend/access/gist/Makefile
#
#-------------------------------------------------------------------------

subdir = src/backend/access/gist
top_builddir = ../../../..
include $(top_builddir)/src/Makefile.global

OBJS = \
	gist.o \
	gistbuild.o \
	gistbuildbuffers.o \
	gistget.o \
	gistproc.o \
	gistscan.o \
	gistsplit.o \
	gistutil.o \
	gistvacuum.o \
	gistvalidate.o \
	gistxlog.o

include $(top_srcdir)/src/backend/common.mk

gistxlog.o: $(srcdir)/dm_gist_xlog_idx.c $(top_srcdir)/src/include/access/dm_page_redo.h

# SPDX-License-Identifier: GPL-2.0
# Copyright(c) 1999 - 2018 Intel Corporation.

#
# Makefile for the Intel(R) PRO/1000 ethernet driver
#

obj-m += e1000e-ethercat.o

e1000e-ethercat-objs := 82571.o ich8lan.o 80003es2lan.o \
		mac.o manage.o nvm.o phy.o \
		param.o ethtool.o netdev.o ptp.o

# -I$(src) lets the ftrace re-include (./e1000e_trace.h from define_trace.h)
# resolve for this out-of-tree module; the kernel does not add the module
# source dir to the include path on its own.
ccflags-y+=-I$(src) -I$(src)/../../../../../../
KBUILD_EXTRA_SYMBOLS=$(src)/../../../../../../Module.symvers

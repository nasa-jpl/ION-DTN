# configure.ac for ION
# Samuel Jero
# June 14, 2013
# Process this file with autoconf to produce a configure script.
# Refactored by JPL ION development team

AC_PREREQ([2.69])

AC_INIT([ION], [4.2.1-a.2], [https://github.com/nasa-jpl/ION-DTN/issues], [],
        [https://github.com/nasa-jpl/ION-DTN])

AM_INIT_AUTOMAKE([1.16 subdir-objects -Wall foreign serial-tests])
AM_SILENT_RULES([yes])
AM_MAINTAINER_MODE([enable])

# some source file that will ensure that you are in the right directory.
AC_CONFIG_SRCDIR([ici/include/ion.h])
AC_CONFIG_HEADERS([config.h])
AC_CONFIG_MACRO_DIRS([m4])

m4_pattern_forbid([^PKG_])
PKG_PROG_PKG_CONFIG

BP_PKG_REQUIRES_PRIVATE=
BP_PKG_LIBS_PRIVATE=

## -----checking wsl type------------------------------------------------------------------- ##
virtual_device_name=`uname -r`;
SUB="Microsoft";
SUB2="wsl2";
SUB3="WSL2";
case $virtual_device_name in
  *"$SUB2"*)
  SUB=NULL;
  ;;
esac
case $virtual_device_name in
  *"$SUB3"*)
  SUB=NULL;
  ;;
esac

# check uname -r contains wsl1 or not
case $virtual_device_name in
  *"$SUB"*)
  echo -n "You can not install ION-DTN on WSL1 but you can install WSL2 and run ION-DTN on it."
  echo
  exit 0;
  ;;
esac

## -----checking wsl type------------------------------------------------------------------- ##



dnl =============================================================
dnl Baseline tool checks
dnl =============================================================
AC_PROG_CC               dnl find a C compiler and set $CC
AM_PROG_CC_C_O           dnl enable “-c -o file.o file.c” portability
m4_ifdef([AM_PROG_AR],   dnl Automake ≥ 1.12 wants this
          [AM_PROG_AR])  dnl (harmless no-op on older Automake)

using_gcc=no
AS_IF([test "x$GCC" = "xyes"],
  [AC_COMPILE_IFELSE([AC_LANG_SOURCE([[
#ifdef __clang__
#error
#endif
  ]])], [using_gcc=yes], [using_gcc=no])])

dnl =============================================================
dnl  Prefer ISO C11/C18, fall back to ISO C99  (portable  ≥ Autoconf 2.60)
dnl =============================================================
AC_CACHE_CHECK([whether $CC supports C18 (iso9899:2018)], [ac_cv_c11],
  [save_CFLAGS="$CFLAGS"

  CFLAGS="$CFLAGS -std=iso9899:2018"
  AC_COMPILE_IFELSE(
    [AC_LANG_SOURCE([[#include <stdatomic.h> int main() { return 0; }]])],
    [ac_cv_c11=yes],
    [ac_cv_c11=no])
  CFLAGS="$save_CFLAGS"])

if test "$ac_cv_c11" = yes; then
  AM_CFLAGS="$AM_CFLAGS -std=iso9899:2018"
  AC_DEFINE([ION_HAVE_C11_ATOMICS],[1],
              [Define to 1 if the compiler supports <stdatomic.h>.])
else
  AC_CACHE_CHECK([whether $CC supports C99], [ac_cv_c99],
    [save_CFLAGS="$CFLAGS"
      CFLAGS="$CFLAGS -std=c99"
      AC_COMPILE_IFELSE(
      [AC_LANG_SOURCE([[#include <stdint.h> int main() { return 0; }]])],
       [ac_cv_c99=yes],
       [ac_cv_c99=no])
      CFLAGS="$save_CFLAGS"])
  if test "$ac_cv_c99" = yes; then
    AM_CFLAGS="$AM_CFLAGS -std=c99"
  else
    AC_MSG_ERROR([Your compiler does not support ISO C11 or C99.])
  fi
fi

dnl =============================================================
dnl  Expose to Automake   (needed for 'if !HAVE_C11_ATOMICS')
dnl =============================================================
AM_CONDITIONAL([HAVE_C11_ATOMICS], [test "x$ac_cv_c11" = xyes])

dnl =============================================================
dnl  Explicit atomic-backend selection (optional)
dnl =============================================================
dnl  Integrators may override the automatic tier selection in
dnl  ion_atomic.h by passing --with-atomics={c11,builtin,sync}.
dnl  When unset or "auto", the header's own auto-detection runs.
dnl =============================================================
AC_ARG_WITH([atomics],
  [AS_HELP_STRING([--with-atomics=@<:@auto|c11|builtin|sync@:>@],
     [Atomic backend: auto (default), c11 (<stdatomic.h>), builtin (__atomic_*), sync (__sync_*)])],
  [ion_atomics="$withval"],
  [ion_atomics="auto"])

case "$ion_atomics" in
  auto)    ;;
  c11)     AM_CFLAGS="$AM_CFLAGS -DION_ATOMIC_C11" ;;
  builtin) AM_CFLAGS="$AM_CFLAGS -DION_ATOMIC_BUILTIN" ;;
  sync)    AM_CFLAGS="$AM_CFLAGS -DION_ATOMIC_SYNC" ;;
  *)       AC_MSG_ERROR([Invalid --with-atomics value "$ion_atomics"; use auto, c11, builtin, or sync]) ;;
esac

dnl =============================================================
dnl  Feature-test macros (_POSIX_C_SOURCE / _XOPEN_SOURCE / _DEFAULT_SOURCE)
dnl  are intentionally NOT set globally via AC_DEFINE here.
dnl
dnl  ici/include/platform.h is the single source of truth for ION's
dnl  feature-test macro strategy: it sets the right combination per
dnl  platform (Linux, FreeBSD, Solaris, RTEMS, VxWorks) under
dnl  `#ifndef` guards so that any translation unit can override with
dnl  a more conservative value by defining the macro before including
dnl  platform.h.  Setting these macros in config.h (which is forced
dnl  onto every TU via `-include config.h`) would silently override
dnl  per-file conservative values such as the POSIX.1-2001 (200112L)
dnl  definitions used by bpv7/epp/stub/epp_loopback_provider.c and
dnl  bpv7/spp/stub/spp_loopback_provider.c, exposing a wider API
dnl  surface than those files requested.
dnl =============================================================

AC_PROG_INSTALL
AC_PROG_MAKE_SET
LT_INIT


# Check for library functions
AC_CHECK_FUNCS([pow])


# Check Platform and Architecture
PLATFORM=""
S_LIB_END="so"
# Initialize PKG_CONFIG_CFLAGS for external applications
PKG_CONFIG_CFLAGS=""

# Template for linux define - comment set once to avoid m4 macro processing issue
# where all AC_DEFINE comments are seen regardless of shell if-elif-else logic
AH_TEMPLATE([linux],[Build Linux specific platform code.])

case $host_os in
  darwin*)
    AC_DEFINE([darwin],[1],[Build Darwin specific platform code.])
    AC_DEFINE([unix],[1],[Build Unix specific platform code.])
    PLATFORM="darwin"
    S_LIB_END="dylib"
    if test $host_cpu = "x86_64" ; then
      AM_CFLAGS="$AM_CFLAGS -D__unix__ -Ddarwin -DSPACE_ORDER=3 -m64"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__unix__ -Ddarwin -DSPACE_ORDER=3"
      echo "Build 64-bit Darwin specific platform code."
    elif test $host_cpu = "aarch64" ; then
      AM_CFLAGS="$AM_CFLAGS -D__unix__ -Ddarwin -DSPACE_ORDER=3 -m64"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__unix__ -Ddarwin -DSPACE_ORDER=3"
      echo "Build 64-bit ARM Darwin specific platform code."
    elif test $host_cpu = "arm" ; then
      AM_CFLAGS="$AM_CFLAGS -D__unix__ -Ddarwin -DSPACE_ORDER=3 -m64"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__unix__ -Ddarwin -DSPACE_ORDER=3"
      echo "Build 64-bit ARM Darwin specific platform code."
    else
      AM_CFLAGS="$AM_CFLAGS -D__unix__ -Ddarwin -DSPACE_ORDER=2 -m32"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__unix__ -Ddarwin -DSPACE_ORDER=2"
      echo "Build 32-bit Darwin specific platform code."
    fi
    ;;
  linux*)
    PLATFORM="linux"
    # Add to PKG_CONFIG_CFLAGS
    PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__unix__ -D__linux__"
    if test $host_cpu = "x86_64" ; then
      AC_DEFINE([linux],[1])
      AM_CFLAGS="$AM_CFLAGS -D__unix__ -D__linux__ -DSPACE_ORDER=3 -fno-strict-aliasing"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__unix__ -D__linux__ -DSPACE_ORDER=3"
      echo "Build 64-bit Linux specific platform code."
    elif test $host_cpu = "aarch64" ; then
      AC_DEFINE([linux],[1])
      AM_CFLAGS="$AM_CFLAGS -D__unix__ -D__linux__ -DSPACE_ORDER=3 -fno-strict-aliasing"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__unix__ -D__linux__ -DSPACE_ORDER=3"
      echo "Build 64-bit Linux specific platform code."
    else
      AC_DEFINE([linux],[1])
      AM_CFLAGS="$AM_CFLAGS -D__unix__ -D__linux__ -DSPACE_ORDER=2 -fno-strict-aliasing"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__unix__ -D__linux__ -DSPACE_ORDER=2"
      echo "Build 32-bit Linux specific platform code."
    fi
    ;;
  *bsd*)
    AC_DEFINE([freebsd],[1],[Build Freebsd specific platform code.])
    PLATFORM="bsd"
    AM_LDFLAGS="$AM_LDFLAGS -lexecinfo"
    case $host_cpu in
      x86_64|amd64)
        AM_CFLAGS="$AM_CFLAGS -D__BSD_VISIBLE -D__unix__ -Dfreebsd -DSPACE_ORDER=3 -m64"
        PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__BSD_VISIBLE -D__unix__ -Dfreebsd -DSPACE_ORDER=3"
        echo "Build 64-bit Freebsd specific platform code."
        ;;
      *)
        AM_CFLAGS="$AM_CFLAGS -D__BSD_VISIBLE -D__unix__ -Dfreebsd -DSPACE_ORDER=2 -m32"
        PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -D__BSD_VISIBLE -D__unix__ -Dfreebsd -DSPACE_ORDER=2"
        echo "Build 32-bit Freebsd specific platform code."
        ;;
    esac
    ;;
  solaris*)
    PLATFORM="solaris"
    build_solaris=yes

    # ISO C standard flags already selected above; avoid gnu99
    # If using non-GCC Solaris compilers (e.g., Solaris Studio), add -xc99=all
    if test "$GCC" != "yes"; then
      AC_MSG_NOTICE([Non-GCC Solaris compiler detected, using -xc99=all])
      AM_CFLAGS="$AM_CFLAGS -xc99=all"
    else
      AC_MSG_NOTICE([GCC on Solaris: relying on earlier -std=c11/c99 detection])
    fi

    if test "$BUILD_32_ON_64_SOLARIS" = "1"; then
      if test "$CC" = "gcc"; then
        AC_MSG_ERROR([You must compile with Solaris Studio CC when building 32-bit on 64-bit Solaris (configure with CC={path to Solaris Studio CC})])
      fi
      NO_WALL_WERROR_WALL=1
      AC_DEFINE([solaris],[1],[Build Solaris specific platform code.])
      AM_LDFLAGS="$AM_LDFLAGS -lrt -lsocket -lnsl"

      AM_CFLAGS="$AM_CFLAGS -Dsolaris -D__unix__ -D__SVR4 -D_REENTRANT -DLONG_LONG_OKAY=0 -DSPACE_ORDER=2 -xmemalign=4i -features=extensions -xalias_level=any -xbuiltin=%none"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -Dsolaris -D__unix__ -D__SVR4 -D_REENTRANT -DLONG_LONG_OKAY=0 -DSPACE_ORDER=2"
      echo "Build 32-bit ION on 64-bit solaris"
    elif test $host_cpu = "sparc" ; then
      AC_DEFINE([solaris],[1],[Build Solaris specific platform code.])
      AM_LDFLAGS="$AM_LDFLAGS -lrt -lsocket -lnsl"
      AM_CFLAGS="$AM_CFLAGS -Dsolaris -D__unix__ -D__SVR4 -D_REENTRANT -fno-strict-aliasing -fno-builtin -DSPACE_ORDER=3"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -Dsolaris -D__unix__ -D__SVR4 -D_REENTRANT -DSPACE_ORDER=3"
      echo "Build Solaris/SPARC specific platform code."
    else
      AC_DEFINE([solaris],[1],[Build Solaris specific platform code.])
      AM_LDFLAGS="$AM_LDFLAGS -lrt -lsocket -lnsl"
      AM_CFLAGS="$AM_CFLAGS -Dsolaris -D__unix__ -D__SVR4 -D_REENTRANT -fno-strict-aliasing -DSPACE_ORDER=3"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -Dsolaris -D__unix__ -D__SVR4 -D_REENTRANT -DSPACE_ORDER=3"
      echo "Build Solaris specific platform code."
    fi
    # Do bitness check
    AS_IF([test "x$ISAINFO" != "xno"],
          [isainfo_b=`isainfo -b`],
          [isainfo_b="x"])
    if test "$BUILD_32_ON_64_SOLARIS" = "1"; then
      AM_CFLAGS="$AM_CFLAGS -m32"
      echo "Build 32-bit code on 64-bit machine"
    elif test "$isainfo_b" = "64"; then
      AM_CFLAGS="$AM_CFLAGS -m64"
      echo "Build 64-bit code"
    else
      AM_CFLAGS="$AM_CFLAGS -m32"
      echo "Build 32-bit code"
    fi
    ;;
  vxworks*)
    AC_DEFINE([vxworks],[1],[Build VXWorks specific platform code.])
    PLATFORM="vxworks"
    ;;
  *)
    AC_MSG_ERROR(["OS $host_os is not supported"])
esac


##Process user flags

#
# Disable installation messaging
#
AC_ARG_ENABLE([install-messages],
  [AS_HELP_STRING([--disable-install-messages],
                  [disable extraneous messages on install])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-install-messages])])],
  [enable_install_messages=yes])
AM_CONDITIONAL([ENABLE_INSTALL_MESSAGES],
               [test "x$enable_install_messages" != xno])

#
# ION will build BPv7 only
#

VER="4.2.1-a.2"
VER="-DVNAME=ION-OPEN-SOURCE-$VER"
AM_CFLAGS="$AM_CFLAGS $VER -DBUILD_BPv7"
PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS $VER -DBUILD_BPv7"
BUILD_BPv7=true
BP_DIR="bpv7"
AC_SUBST([BP_DIR])
echo "Building ION with BP version 7"
AM_CONDITIONAL(BUILD_BPv7, test x$BUILD_BPv7 = xtrue)

#
# allow the user running configure to disable IMC
#
AC_ARG_ENABLE([imc],
  [AS_HELP_STRING([--disable-imc], [disable Interplanetary Multicast])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-imc])])],
  [enable_imc=yes])

#
# allow the user running configure to disable TC (Trusted Collective TCA/TCC)
#
AC_ARG_ENABLE([tc],
  [AS_HELP_STRING([--disable-tc], [disable Trusted Collective (TCA/TCC)])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-tc])])],
  [enable_tc=yes])

AS_IF([test "x$enable_tc" != xno && test "x$enable_imc" = xno],
  [AC_MSG_ERROR(
    [Invalid configuration: Trusted Collective (--enable-tc) \
cannot function without Interplanetary Multicast (--enable-imc).])])

AS_IF([test "x$enable_imc" != xno],
  [AM_CFLAGS="$AM_CFLAGS -DENABLE_IMC"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DENABLE_IMC"])
AM_CONDITIONAL([ENABLE_IMC], [test "x$enable_imc" != xno])

AS_IF([test "x$enable_tc" != xno],
  [AM_CFLAGS="$AM_CFLAGS -DENABLE_TC"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DENABLE_TC"])
AM_CONDITIONAL([ENABLE_TC], [test "x$enable_tc" != xno])

#
# allow the user running configure to disable DGR
#
AC_ARG_ENABLE([dgr],
  [AS_HELP_STRING([--disable-dgr], [disable DGR convergence layer])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-dgr])])],
  [enable_dgr=yes])
AS_IF([test "x$enable_dgr" != xno],
  [AM_CFLAGS="$AM_CFLAGS -DENABLE_DGR"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DENABLE_DGR"])
AM_CONDITIONAL([ENABLE_DGR], [test "x$enable_dgr" != xno])

#
# allow the user running configure to disable DTPC
#
AC_ARG_ENABLE([dtpc],
  [AS_HELP_STRING([--disable-dtpc], [disable DTPC protocol])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-dtpc])])],
  [enable_dtpc=yes])
AS_IF([test "x$enable_dtpc" != xno],
  [AM_CFLAGS="$AM_CFLAGS -DENABLE_DTPC"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DENABLE_DTPC"])
AM_CONDITIONAL([ENABLE_DTPC], [test "x$enable_dtpc" != xno])

#
# allow the user running configure to enable BIBE (opt-in; deprecated)
#
# The in-tree Bundle-in-Bundle Encapsulation convergence layer is DISABLED
# by default as of ION 4.2.1 and is slated for removal in 4.2.2.  Build it
# with --enable-bibe only where an existing deployment still requires it.
#
AC_ARG_ENABLE([bibe],
  [AS_HELP_STRING([--enable-bibe],
     [build the deprecated Bundle-in-Bundle Encapsulation CL (slated for removal in 4.2.2)])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-bibe])])],
  [enable_bibe=no])
AS_IF([test "x$enable_bibe" = xyes],
  [AC_MSG_WARN([BIBE is deprecated and is slated for removal in ION 4.2.2.])
   AM_CFLAGS="$AM_CFLAGS -DENABLE_BIBE"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DENABLE_BIBE"])
AM_CONDITIONAL([ENABLE_BIBE], [test "x$enable_bibe" = xyes])

AC_ARG_ENABLE([nm],
  [AS_HELP_STRING([--disable-nm], [disable network management])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-nm])])],
  [enable_nm=yes])
AS_IF([test "x$enable_nm" != xno],
  [AC_MSG_WARN([Building deprecated in-tree NM (use --disable-nm to disable). \
Use DTNMA instead: https://github.com/JHUAPL-DTNMA/dtnma-tools])])
AM_CONDITIONAL([ENABLE_NM], [test "x$enable_nm" != xno])

#
# allow the user running configure to enable AMS_INDUSTRIAL
#
AC_ARG_ENABLE([ams-industrial],
  [AS_HELP_STRING([--enable-ams-industrial], [enable AMS_INDUSTRIAL])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-ams-industrial])])],
  [enable_ams_industrial=no])
AS_IF([test "x$enable_ams_industrial" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DAMS_INDUSTRIAL"])

#
# allow the user running configure to enable the debug SDR free-list sweep:
# validate the large-pool free list at every transaction commit so that a
# corrupt link is caught in -- and attributed to -- the writing transaction.
# Off by default; adds one free-list walk per modifying commit (cheap on a
# DRAM/PMEM SDR, a syscall per fetch on a file-backed SDR).
#
AC_ARG_ENABLE([sdr-freelist-sweep],
  [AS_HELP_STRING([--enable-sdr-freelist-sweep], [debug: validate the SDR large-pool free list at every transaction commit])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-sdr-freelist-sweep])])],
  [enable_sdr_freelist_sweep=no])
AS_IF([test "x$enable_sdr_freelist_sweep" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DSDR_FREELIST_SWEEP"])

#
# allow the user running configure to enable CGR route-computation cost
# instrumentation.  cgrfetch(1) then prints a per-computation cost breakdown
# line splitting one CGR route computation into its enumeration (Dijkstra +
# Yen) and selection phases.  Off by default; a developer/profiling aid with
# no effect otherwise.
#
AC_ARG_ENABLE([cgr-bench],
  [AS_HELP_STRING([--enable-cgr-bench], [instrument CGR route-computation cost (cgrfetch prints a cost breakdown)])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-cgr-bench])])],
  [enable_cgr_bench=no])
AS_IF([test "x$enable_cgr_bench" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DENABLE_CGR_BENCH"])

#
# allow the user running configure to enable the enhanced watch character option
#
AC_ARG_ENABLE([ewchar],
  [AS_HELP_STRING([--enable-ewchar], [enable enhanced watch characters])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-ewchar])])],
  [enable_ewchar=no])
AS_IF([test "x$enable_ewchar" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DEWCHAR"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DEWCHAR"])
AM_CONDITIONAL([ENABLE_EWCHAR], [test "x$enable_ewchar" = xyes])

#
# allow the user running configure to enable the command line history option
# Uses bundled linenoise library (BSD-2-Clause)
#
AC_ARG_ENABLE([commandline-history],
  [AS_HELP_STRING([--enable-commandline-history],
                  [enable command line history using bundled linenoise])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-commandline-history])])],
  [enable_commandline_history=no])
AS_IF([test "x$enable_commandline_history" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DINPUT_HISTORY"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DINPUT_HISTORY"])
AM_CONDITIONAL([ENABLE_CMD_HIST],
               [test "x$enable_commandline_history" = xyes])

#
# allow the user running configure to enable high-speed ION
#
AC_ARG_ENABLE([high-speed],
  [AS_HELP_STRING([--enable-high-speed],
                  [Enable high-speed ION, increases memory usage.])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-high-speed])])],
  [enable_high_speed=no])
AS_IF([test "x$enable_high_speed" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DENABLE_HIGH_SPEED"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DENABLE_HIGH_SPEED"])
AM_CONDITIONAL([ENABLE_HIGH_SPEED], [test "x$enable_high_speed" = xyes])

AC_ARG_ENABLE([legacy-aliases],
  [AS_HELP_STRING([--disable-legacy-aliases], [Disable deprecated aliases])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-legacy-aliases])])],
  [enable_legacy_aliases=yes])
AS_IF([test "x$enable_legacy_aliases" != xno],
  [AM_CPPFLAGS="$AM_CPPFLAGS -DION_USE_LEGACY_ALIASES"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DION_USE_LEGACY_ALIASES"])

#
# allow the user running configure to enable LTP UDP multisend (sendmmsg batching)
#
AC_ARG_ENABLE([ltp-udp-multisend],
  [AS_HELP_STRING([--enable-ltp-udp-multisend],
                  [Enable LTP UDP multisend (sendmmsg batching, Linux only)])],
  [AS_CASE(["${enableval}"],
     [yes],
     [AS_IF([test "x$PLATFORM" != xlinux],
            [AC_MSG_ERROR([--enable-ltp-udp-multisend requires Linux.])])],
     [no],
     [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-ltp-udp-multisend])])],
  [enable_ltp_udp_multisend=no])
AS_IF([test "x$enable_ltp_udp_multisend" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DUDP_MULTISEND"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DUDP_MULTISEND"])
AM_CONDITIONAL([ENABLE_LTP_UDP_MULTISEND],
               [test "x$enable_ltp_udp_multisend" = xyes])

#
# allow the user running configure to enable SDR performance instrumentation
#
AC_ARG_ENABLE([sdr-perf],
  [AS_HELP_STRING([--enable-sdr-perf],
                  [Enable SDR transaction performance instrumentation])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-sdr-perf])])],
  [enable_sdr_perf=no])
AS_IF([test "x$enable_sdr_perf" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DSDR_PERF_INSTRUMENTATION"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DSDR_PERF_INSTRUMENTATION"])
AM_CONDITIONAL([ENABLE_SDR_PERF], [test "x$enable_sdr_perf" = xyes])

#
# allow the user running configure to force the use of Posix Named Semaphores over the
# otherwise recommended system. This might not produce a running system on some platforms
AC_ARG_ENABLE([force-posix-named-semaphores],
  [AS_HELP_STRING([--enable-force-posix-named-semaphores],
     [Force the use of Posix Named Semaphores,
      which are faster than SVR4,
      but might not work on this platform])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} \
for --enable-force-posix-named-semaphores])])],
  [enable_force_posix_named_semaphores=no])
AS_IF([test "x$enable_force_posix_named_semaphores" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DFORCE_POSIX_NAMED_SEMAPHORES"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DFORCE_POSIX_NAMED_SEMAPHORES"])
AM_CONDITIONAL([ENABLE_FORCE_POSIX_NAMED_SEMAPHORES],
               [test "x$enable_force_posix_named_semaphores" = xyes])

#
# allow the user running configure to force the use of SVR4 Semaphores over the
# otherwise recommended system. They are supported on all process-based platforms
AC_ARG_ENABLE([force-svr4-semaphores],
  [AS_HELP_STRING([--enable-force-svr4-semaphores],
     [Force the use of SVR4 Semaphores,
      which are supported on most platforms,
      but might be slower])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} \
for --enable-force-svr4-semaphores])])],
  [enable_force_svr4_semaphores=no])
AS_IF([test "x$enable_force_svr4_semaphores" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DFORCE_SVR4_SEMAPHORES"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DFORCE_SVR4_SEMAPHORES"])
AM_CONDITIONAL([ENABLE_FORCE_SVR4_SEMAPHORES],
               [test "x$enable_force_svr4_semaphores" = xyes])

AS_IF([test "x$enable_force_posix_named_semaphores" = xyes &&] \
      [test "x$enable_force_svr4_semaphores" = xyes],
  [AC_MSG_ERROR([cannot force both POSIX named semaphores \
and SVR4 semaphores simultaneously.])])

# Set up conditional for POSIX Named Semaphores
# By default (on Linux, FreeBSD, macOS, Solaris), POSIX Named Semaphores are used
# unless --enable-force-svr4-semaphores was specified
AM_CONDITIONAL([USING_POSIX_NAMED_SEMAPHORES],
  [test "x$enable_force_svr4_semaphores" != xyes])

#
# allow the user running configure to enable bpsec debugging
#
AC_ARG_ENABLE([bpsec-debugging],
  [AS_HELP_STRING([--enable-bpsec-debugging],
     [Enable bpsec debugging (levels 1-4).
      If level is omitted,
      defaults to level 4. @<:@default=no@:>@])],
  [AS_CASE(["$enableval"],
     [no], [],
     [1|2|3|4], [bpsec_lvl="$enableval"],
     [yes|*],
     [bpsec_lvl=4
      AS_IF([test "x$enableval" != xyes],
        [AC_MSG_WARN([invalid bpsec debugging level '$enableval'; \
defaulting to level 4])])])],
  [enable_bpsec_debugging=no])

AS_IF([test "x$enable_bpsec_debugging" != xno],
  [echo "BPSEC Debugging enabled. Using level $bpsec_lvl."
   bpsec_flags="-DBPSEC_DEBUGGING=1 -DBPSEC_DEBUG_LVL=$bpsec_lvl"
   bpsec_flags="$bpsec_flags -DBCB_DEBUGGING=1 -DBCB_TEST_LOGGING=1"
   bpsec_flags="$bpsec_flags -DBIB_DEBUGGING=1 -DBIB_TEST_LOGGING=1"
   AM_CFLAGS="$AM_CFLAGS $bpsec_flags"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS $bpsec_flags"])

#
# allow the user running configure to enable UniBo CGR
#
AC_ARG_ENABLE([unibo-cgr],
  [AS_HELP_STRING([--enable-unibo-cgr], [enable University of Bologna CGR])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-unibo-cgr])])],
  [enable_unibo_cgr=no])
AS_IF([test "x$enable_unibo_cgr" = xyes],
  [# Check if bpv7/cgr/Unibo-CGR directory exists and is non-empty
   AC_MSG_CHECKING([for Unibo-CGR directory under bpv7/cgr])
   AS_IF([test -d "$srcdir/bpv7/cgr/Unibo-CGR" &&] \
         [ls "$srcdir/bpv7/cgr/Unibo-CGR"/* >/dev/null 2>&1],
     [AC_MSG_RESULT([yes])
      AC_DEFINE([UNIBO_CGR], [1], [Define to 1 to build Unibo-CGR])
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DUNIBO_CGR"
      AC_MSG_NOTICE([Building ION with UniBo CGR code])],
     [AC_MSG_RESULT([no])
      AC_MSG_ERROR([Unibo-CGR is not installed, please see the unibo-cgr \
  module under /contrib folder for installation instructions.])])],
  [AC_DEFINE([UNIBO_CGR],[0],[Define to 1 to build Unibo-CGR])])
AM_CONDITIONAL([UNIBO_CGR], [test "x$enable_unibo_cgr" = xyes])

#
# allow the user running configure to disable man page creation
#
AC_ARG_ENABLE([man-pages],
  [AS_HELP_STRING([--disable-man-pages],[disable man page creation])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-man-pages])])],
  [enable_man_pages=yes])
AS_IF([test "x$enable_man_pages" != xno],
      [AM_CFLAGS="$AM_CFLAGS -DENABLE_MAN_PAGES"])
AM_CONDITIONAL([ENABLE_MAN_PAGES], [test "x$enable_man_pages" != xno])

#
# Allow user to enable crypto
#
# To Enable crypto, use "./configure --enable-crypto-mbedtls"
AC_ARG_ENABLE([crypto-mbedtls],
  [AS_HELP_STRING([--enable-crypto-mbedtls],[Turn on cryptography using MBEDTLS])],
  [AS_CASE(["$enableval"],
     [yes], [CRYPTO_MBEDTLS=true],
     [no], [CRYPTO_MBEDTLS=false],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-crypto-mbedtls])])],
  [CRYPTO_MBEDTLS=false])
csi_suite_name="NULL Suites"
AS_IF([test "x$CRYPTO_MBEDTLS" = xtrue],
      [csi_suite_name="Mbed TLS Suites"],
      [AC_MSG_NOTICE([Mbed TLS Crypto disabled, building with NULL SUITES.])])
AC_DEFINE_UNQUOTED([CSI_SUITE_NAME], ["$csi_suite_name"], [Cipher suite name])
AM_CONDITIONAL([CRYPTO_MBEDTLS], [test "x$CRYPTO_MBEDTLS" = xtrue])

if test x$CRYPTO_MBEDTLS = xtrue; then
  echo "------------------------------------------"
  echo "Turning on MBEDTLS Crypto"
  echo "------------------------------------------"

  if test -z "${MBED_LIB_PATH}"; then
    MBED_LIB_PATH="/usr/local/lib"
  fi

  if test -z "${MBED_INC_PATH}"; then
    MBED_INC_PATH="/usr/local/include"
  fi

  # EVALUATE: use -rpath for locating runtime library
  # AM_LDFLAGS="$AM_LDFLAGS -Wl, -rpath, $MBED_LIB_PATH"

  AC_CHECK_FILES(
    [$MBED_LIB_PATH/libmbedtls.$S_LIB_END $MBED_LIB_PATH/libmbedx509.$S_LIB_END $MBED_LIB_PATH/libmbedcrypto.$S_LIB_END],
    [CRYPTO_LIBS="-lmbedtls -lmbedx509 -lmbedcrypto -L$MBED_LIB_PATH"
     AM_CFLAGS="$AM_CFLAGS -I$MBED_INC_PATH"
     PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -I$MBED_INC_PATH"],
    [AC_MSG_WARN([If you have MbedTLS installed in a non-standard location, add MBED_LIB_PATH=<path-to-mbedtls-sharedlibrary> and MBED_INC_PATH=<path-to-mbedtls-header-files> to the ./configure command line.])
     AC_MSG_ERROR([You need to have the MbedTLS dynamic library installed or use --disable-crypto.])]
  )

  #AC_DEFINE([CRYPTO_MBEDTLS],1, [Enable MBEDTLS Crypto])
  AC_SUBST([CRYPTO_MBEDTLS], ["1"])
else
  AC_SUBST([CRYPTO_LIBS], [""] )
  AC_SUBST([CRYPTO_MBEDTLS], ["0"])
fi

#
# Allow user to build with BSL (Bundle Protocol Security Library)
#
# To build with BSL, use "./configure --with-bsl"
AC_ARG_WITH([bsl],
  [AS_HELP_STRING([--with-bsl], [use BPSec Library @<:@default=no@:>@])],
  [AS_CASE(["$withval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${withval} for --with-bsl])])],
  [with_bsl=no])

# Test-only: use the fixed RFC 9173 Appendix A content-encryption key and
# IV vectors instead of a CSPRNG.  Requires --with-bsl.  NOT for
# operational use (see ION_BSL_TEST_VECTORS handling below).
AC_ARG_ENABLE([bsl-test-vectors],
  [AS_HELP_STRING([--enable-bsl-test-vectors],
     [(BSL, test only) use fixed RFC 9173 Appendix A key/IV vectors
      instead of a CSPRNG; NOT for operational use])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-bsl-test-vectors])])],
  [enable_bsl_test_vectors=no])

AS_IF([test "x$enable_bsl_test_vectors" = xyes && test "x$with_bsl" != xyes],
  [AC_MSG_ERROR([--enable-bsl-test-vectors requires --with-bsl])])

# BSL test vectors: replace the CSPRNG-backed content-encryption key
# and IV generator with the fixed RFC 9173 Appendix A test vectors.
# For interop/regression reproduction of the Appendix A byte-exact
# vectors ONLY.  A build with this flag reuses a fixed key and IV,
# which defeats confidentiality, so it must never be used
# operationally; it is off unless explicitly requested.
AS_IF([test "x$enable_bsl_test_vectors" = xyes && test "x$with_bsl" = xyes],
  [AC_DEFINE([ION_BSL_TEST_VECTORS], [1],
    [(BSL, test only) use fixed RFC 9173 Appendix A key/IV vectors
     instead of a CSPRNG.  NOT for operational use.])
   AC_MSG_WARN([ION_BSL_TEST_VECTORS enabled: content-encryption keys \
and IVs are FIXED RFC 9173 test vectors, not random. \
Do not use this build operationally.])])

#
# Allow user to enable TCPCLv4 external CLA (demo prototype)
#
AC_ARG_ENABLE(
  tcpclv4-external,
  [AS_HELP_STRING([--enable-tcpclv4-external],
    [Build TCP4 CLA for external TCPCLv4 agent (demo prototype, requires OpenSSL)])],
  [ENABLE_TCPCLV4_EXTERNAL=yes],
  [ENABLE_TCPCLV4_EXTERNAL=no])

AM_CONDITIONAL([ENABLE_TCPCLV4_EXTERNAL], [test "x$ENABLE_TCPCLV4_EXTERNAL" = "xyes"])

if test "x$ENABLE_TCPCLV4_EXTERNAL" = "xyes"; then
  #
  # Check for OpenSSL (required for TCPCLv4 TLS library)
  #
  PKG_CHECK_MODULES([OPENSSL], [openssl >= 1.1.1], [
    AC_DEFINE([HAVE_OPENSSL], [1], [Define if OpenSSL is available])
    AC_MSG_NOTICE([OpenSSL found: TCPCLv4 TLS support enabled])
  ], [
    AC_MSG_WARN([OpenSSL not found: TCPCLv4 TLS library will not be built])
    AC_MSG_WARN([Install OpenSSL development libraries (libssl-dev) for TLS support])
  ])
else
  echo "TCPCLv4 external CLA: disabled (use --enable-tcpclv4-external to enable)"
fi

#
# Allow user to enable the tcpclv4 TCPCLv4 convergence-layer daemon
# (bpv7/tcpclv4, RFC 9174).  RFC 9174 4.4.3 mandates TLS 1.3; which library
# provides it is confined to one bpv7/tcpclv4/tcpclv4tls_<backend>.c behind
# bpv7/tcpclv4/tcpclv4tls.h, so OpenSSL, GnuTLS and Mbed TLS are all offered.
#
AC_ARG_ENABLE([tcpclv4],
  [AS_HELP_STRING([--enable-tcpclv4],
    [Build the tcpclv4 TCPCLv4 (RFC 9174) convergence-layer daemon;
     requires OpenSSL >= 3.0, GnuTLS >= 3.6.5 or Mbed TLS >= 3.6.1 for
     TLS 1.3])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-tcpclv4])])],
  [enable_tcpclv4=no])

AC_ARG_WITH([tcpclv4-tls],
  [AS_HELP_STRING([--with-tcpclv4-tls=BACKEND],
    [TLS backend for tcpclv4: openssl, gnutls, mbedtls, or auto (default:
     auto, which tries them in that order)])],
  [AS_CASE([$withval],
     [openssl|gnutls|mbedtls|auto], [],
     [AC_MSG_ERROR([--with-tcpclv4-tls: unknown backend "$withval"; use openssl, gnutls, mbedtls or auto.])])],
  [with_tcpclv4_tls=auto])

# OPENSSL_CFLAGS and OPENSSL_LIBS are declared by the OpenSSL check of
# --enable-tcpclv4-external above, and name the OpenSSL tcpclv4 uses too.
AC_ARG_VAR([MBEDTLS_CFLAGS], [C compiler flags for Mbed TLS (tcpclv4)])
AC_ARG_VAR([MBEDTLS_LIBS], [linker flags for Mbed TLS (tcpclv4)])

#
# Control whether AMS debugging info is printed.
#
AC_ARG_ENABLE([ams-debug],
  [AS_HELP_STRING([--enable-ams-debug], [Enable AMS debugging info])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-ams-debug])])],
  [enable_ams_debug=no])
AS_IF([test "x$enable_ams_debug" = xyes],
  [AC_DEFINE([AMSDEBUG], 1, [Enable AMS debugging info])
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DAMSDEBUG"])

#
# Dynamically choose whether or not to instrument code for gcov code coverage
# Default is not to instrument the code for gcov code coverage.
#
AC_ARG_WITH([gcov],
  [AS_HELP_STRING([--with-gcov], [Turn on code coverage instrumentation])],
  [AS_CASE(["$withval"],
     [yes|no], [gcov="${withval}"],
     [AC_MSG_ERROR([bad value ${withval} for --with-gcov])])],
  [gcov=no])
if test "x$gcov" = "xyes" ; then
  echo "Instrument code for gcov coverage analysis... yes"
  CFLAGS="$CFLAGS -g -O0 -fprofile-arcs -ftest-coverage"
  LDFLAGS="$LDFLAGS -fprofile-arcs -ftest-coverage -lgcov"
else
  echo "Instrument code for gcov coverage analysis... no"
fi
AM_CONDITIONAL([ENABLE_GCOV], [test "x$gcov" = "xyes"])

#
# Dynamically choose whether or not to build against expat libraries.
# Expat is needed by AMS if XML configuration files are used.
# Default is not to build against libexpat.
#
AC_ARG_WITH([expat],
  [AS_HELP_STRING([--with-expat], [Turn on libexpat requirements])],
  [AS_CASE(["$withval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${withval} for --with-expat])])],
  [with_expat=no])

#
# If valgrind is present, allow special MTAKE/MRELEASE valgrind tutors.
#
AC_ARG_ENABLE([valgrind],
  [AS_HELP_STRING([--enable-valgrind],
     [Enable valgrind debugging @<:@default=check@:>@])],
  [AS_CASE(["$enableval"],
     [yes|no|check], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-valgrind])])],
  [enable_valgrind=check])

if test "x$enable_valgrind" != xno; then
  AC_CHECK_HEADER(valgrind/valgrind.h,
                  [AC_DEFINE([HAVE_VALGRIND_VALGRIND_H], [1], [enable valgrind macros])
                   valgrind_present=yes],
                  [valgrind_present=no])

  if test "x$enable_valgrind" == xyes && test "x$valgrind_present" == xno; then
    # User specifically requested valgrind but we can't find it.
    AC_MSG_ERROR([valgrind/valgrind.h not found but --enable-valgrind requested])
  fi

  if test "x$valgrind_present" == xyes; then
    # Valgrind < 3.6.1-1 (Debian/Ubuntu) and gcc >= 4.6 triggers "unused-but-set-variable"
    # warnings in the valgrind macros.  This version is present in debian unstable
    # 10/11, and Ubuntu 11.10.
    AC_MSG_CHECKING([if valgrind is compatible with -Wunused-but-set])
    ORIGCFLAGS=$CFLAGS
    CFLAGS="$CFLAGS -Wall -Werror"
    AC_COMPILE_IFELSE(
    [AC_LANG_PROGRAM([[#include <valgrind/valgrind.h>]],
                     [[VALGRIND_MALLOCLIKE_BLOCK(1, 100, 0, 1);
                       VALGRIND_FREELIKE_BLOCK(1, 0);]])],
    [AC_MSG_RESULT([yes]); valgrind_wunused_but_set_compat=yes],
    [AC_MSG_RESULT([no]); valgrind_wunused_but_set_compat=no])
    CFLAGS="$ORIGCFLAGS"

    # If not compatible with -Wset-but-not-used, then disable this warning.
    if test "x$valgrind_wunused_but_set_compat" == "xno"; then
      AC_MSG_NOTICE([adding -Wno-unused-but-set-variable to VALGRIND_COMPAT_CFLAGS])
      AC_SUBST([VALGRIND_COMPAT_CFLAGS], [-Wno-unused-but-set-variable])
    fi
  fi
fi

#
# Allow user to disable fail-fast mode (CORE_FILE_NEEDED)
# By default, assertion failures cause immediate termination with core dump.
# Use --disable-core-file-needed to return error values instead of aborting.
#
AC_ARG_ENABLE([core-file-needed],
  [AS_HELP_STRING([--disable-core-file-needed],[Disable fail-fast mode; assertion failures return errors instead of aborting])],
  [case "${enableval}" in
    yes) AM_CFLAGS="$AM_CFLAGS -DCORE_FILE_NEEDED=1"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DCORE_FILE_NEEDED=1"
      CORE_FILE_NEEDED=yes;;
    no)  AM_CFLAGS="$AM_CFLAGS -DCORE_FILE_NEEDED=0"
      PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DCORE_FILE_NEEDED=0"
      CORE_FILE_NEEDED=no;;
    *) AC_MSG_ERROR([bad value ${enableval} for --enable-core-file-needed]);;
  esac],
  [CORE_FILE_NEEDED=yes])

#
# AddressSanitizer build (diagnostics for memory errors).
# Adds -fsanitize=address to both compile and link flags.
# Off by default; intended for stress/debug runs, not production.
# Note: ION's PSM/SDR custom shared-memory allocators are not instrumented,
# but wild/NULL-pointer dereferences and stack overflow are caught.
#
AC_ARG_ENABLE([asan],
  [AS_HELP_STRING([--enable-asan],[Build with AddressSanitizer (-fsanitize=address); for debugging only])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-asan])])],
  [enable_asan=no])
AS_IF([test "x$enable_asan" = xyes],
  [AC_MSG_CHECKING([if $CC accepts -fsanitize=address])
   saved_CFLAGS="$CFLAGS"
   saved_LDFLAGS="$LDFLAGS"
   CFLAGS="$CFLAGS -fsanitize=address"
   LDFLAGS="$LDFLAGS -fsanitize=address"
   AC_LINK_IFELSE(
     [AC_LANG_PROGRAM([], [])],
     [AC_MSG_RESULT([yes])],
     [AC_MSG_RESULT([no])
      AC_MSG_ERROR([--enable-asan requested, \
but -fsanitize=address is not supported])])
   CFLAGS="$saved_CFLAGS"
   LDFLAGS="$saved_LDFLAGS"

   AM_CFLAGS="$AM_CFLAGS -fsanitize=address -fno-omit-frame-pointer"
   AM_LDFLAGS="$AM_LDFLAGS -fsanitize=address"
   # Under -fsanitize=address ld becomes strict about every reference being
   # satisfied on the link line. Append -ldl (and -lpthread defensively) to
   # LIBS since dlsym needs it.
   LIBS="$LIBS -ldl -lpthread"
   AC_MSG_NOTICE([AddressSanitizer enabled (-fsanitize=address).])
   AC_MSG_NOTICE([  For reliable ASan stacks also pass CFLAGS='-O1 -g' (or -O0);])
   AC_MSG_NOTICE([  the default -O2 inlines frames and makes core backtraces misleading.])
   AC_MSG_NOTICE([  ION's in-process crash handler is auto-disabled under ASan so])
   AC_MSG_NOTICE([  ASan owns SIGSEGV reporting.])])
AM_CONDITIONAL([USING_GCC_ASAN],
  [test "x$using_gcc" = "xyes" && test "x$enable_asan" = "xyes"])

AC_ARG_ENABLE([sysctl-check],
  [AS_HELP_STRING([--disable-sysctl-check],
     [Disable checking sysctl configuration on macOS and FreeBSD])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-sysctl-check])])],
  [enable_sysctl_check=yes])

AS_IF([test "x$enable_sysctl_check" != xno],
  [AC_MSG_NOTICE([checking sysctl configuration...])
   AS_IF(["$srcdir/sysctl_script.sh"], [],
     [AC_MSG_NOTICE(
        [Reconfigure with --disable-sysctl-check to bypass this check.])
      AC_MSG_NOTICE(
        [Update sysctl configuration by running ./install_macos_sysctl.sh])
      AC_MSG_ERROR([sysctl check failed])])])

# AMP default (user can specify version N using this command: "AMP_VERSION=N ./configure")
# This addition resolves the prior GNU "AMP_VERSION ?= 8" lines in Makefile.am
AC_ARG_VAR([AMP_VERSION], [AMP version number])
test -z "$AMP_VERSION" && AMP_VERSION=8
AC_SUBST([AMP_VERSION])

AC_ARG_WITH([mysql],
  [AS_HELP_STRING([--with-mysql], [Enable MySQL support for NM MGR])],
  [AS_CASE(["$withval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${withval} for --with-mysql])])],
  [with_mysql=no])
AM_CONDITIONAL([ENABLE_MYSQL], [test "x$with_mysql" = "xyes"])

AC_ARG_WITH([ncurses],
  [AS_HELP_STRING([--with-ncurses], [Enable NCURSES support for NM MGR])],
  [AS_CASE(["$withval"],
     [yes|no], [ncurses="${withval}"],
     [AC_MSG_ERROR([bad value ${withval} for --with-ncurses])])],
  [ncurses=no])
if test "x$ncurses" = "xyes" ; then
  echo "Build against libncurses... yes"
  CFLAGS="$CFLAGS -DUSE_NCURSES"
  PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DUSE_NCURSES"
else
  echo "Build against libncurses... no"
fi
AM_CONDITIONAL([ENABLE_NCURSES], [test "x$ncurses" = "xyes"])

#
# Select the LTP xlsa (generic link service) transport backend.
# Default 'shm' is the shared-memory benchmark substrate; 'serial' is the
# length-framed byte-stream backend used for hardware adaptation and for
# loop testing against a socat pty pair.  See ltp/xlsa/doc/DESIGN.md.
#
AC_ARG_WITH([xlsa-backend],
  [AS_HELP_STRING([--with-xlsa-backend=BACKEND],
    [LTP xlsa transport backend: shm (default) or serial])],
  [XLSA_BACKEND=$withval],
  [XLSA_BACKEND=shm])
AS_CASE([$XLSA_BACKEND],
  [shm|serial], [],
  [AC_MSG_ERROR([invalid --with-xlsa-backend value: $XLSA_BACKEND (expected shm or serial)])])
echo "LTP xlsa backend... $XLSA_BACKEND"
AC_SUBST([XLSA_BACKEND])

# xport_shm calls shm_open / shm_unlink, which on Linux/Solaris live in
# librt; on macOS, BSD, and some other platforms they are in libc.  Probe
# for which we need and substitute the result into libxlsa's LIBADD so we
# do not force every other link line through -lrt.
XLSA_LIBS=""
AC_CHECK_FUNC([shm_open], [],
  [AC_CHECK_LIB([rt], [shm_open],
    [XLSA_LIBS="-lrt"],
    [AC_MSG_ERROR([cannot find shm_open in libc or librt -- required by ltp/xlsa])])])
AC_SUBST([XLSA_LIBS])

#
# allow the user running configure to choose the TCPCL_LOW_CYCLE option
#
AC_ARG_ENABLE([tcpcl-low-cycle],
  [AS_HELP_STRING([--enable-tcpcl-low-cycle], [enable TCPCL_LOW_CYCLE option])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-tcpcl-low-cycle])])],
  [enable_tcpcl_low_cycle=no])
AS_IF([test "x$enable_tcpcl_low_cycle" = xyes],
  [AM_CFLAGS="$AM_CFLAGS -DTCPCL_LOW_CYCLE"
   PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DTCPCL_LOW_CYCLE"
   AC_MSG_NOTICE([Enabling TCPCL_LOW_CYCLE... yes])]
)

if test "x$ENABLE_TCPCLV4_EXTERNAL" = "xyes"; then
#
# TCP4 CLA slot size and slot count configuration
#
AC_ARG_WITH([tcp4-slot-size],
  [AS_HELP_STRING([--with-tcp4-slot-size=SIZE],
    [TCP4 CLA slot size in MB (default: 1, recommended: 5 for 50MB bundles)])],
  [tcp4_slot_size=$withval],
  [tcp4_slot_size=1])

AC_ARG_WITH([tcp4-num-slots],
  [AS_HELP_STRING([--with-tcp4-num-slots=COUNT],
    [TCP4 CLA number of slots per pool (default: 8)])],
  [tcp4_num_slots=$withval],
  [tcp4_num_slots=8])

# Convert MB to bytes and validate
tcp4_slot_bytes=$((tcp4_slot_size * 1024 * 1024))
tcp4_pool_mb=$((tcp4_slot_size * tcp4_num_slots))
tcp4_duct_mb=$((tcp4_pool_mb * 2))

if test "$tcp4_slot_bytes" -lt 65536 ; then
  AC_MSG_ERROR([TCP4 slot size must be at least 0.0625 MB (64KB)])
fi

if test "$tcp4_num_slots" -lt 2 ; then
  AC_MSG_ERROR([TCP4 number of slots must be at least 2])
fi

# Add to CFLAGS
AM_CFLAGS="$AM_CFLAGS -DTCP4CLA_SLOT_SIZE=$tcp4_slot_bytes"
AM_CFLAGS="$AM_CFLAGS -DTCP4CLA_NUM_SLOTS=$tcp4_num_slots"
PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DTCP4CLA_SLOT_SIZE=$tcp4_slot_bytes"
PKG_CONFIG_CFLAGS="$PKG_CONFIG_CFLAGS -DTCP4CLA_NUM_SLOTS=$tcp4_num_slots"

echo "TCP4 CLA configuration:"
echo "  Slot size:     $tcp4_slot_size MB"
echo "  Num slots:     $tcp4_num_slots"
echo "  Memory/pool:   $tcp4_pool_mb MB"
echo "  Memory/duct:   $tcp4_duct_mb MB (TX + RX)"
fi # ENABLE_TCPCLV4_EXTERNAL

# Check for programs to build documentation
AS_IF([test "x$enable_man_pages" != xno],
  [AC_CHECK_PROGS([POD2MAN], [pod2man])
   AS_IF([test "x$POD2MAN" = "x"], [AC_MSG_ERROR([could not find pod2man])])])

# Check for libraries.
ORIGCFLAGS="$CFLAGS"
CFLAGS="$AM_CFLAGS $CFLAGS"

using_bsl=no
AS_IF([test "x$with_bsl" = "xyes"],
  [PKG_CHECK_MODULES([BSL], [bsl >= 2.0.1 bsl < 3 bsl-sample-pp bsl-default-sc])
   PKG_CHECK_VAR([bsl_libdir], [bsl], [libdir], [],
     [AC_MSG_ERROR([bsl.pc is missing libdir variable])])
   saved_LDFLAGS="$LDFLAGS"
   saved_LIBS="$LIBS"
   LDFLAGS="-L$bsl_libdir $LDFLAGS"
   AC_SEARCH_LIBS([MockBPA_KeyStore_Init], [bsl_mock_bpa],
     [saved_CPPFLAGS="$CPPFLAGS"
      CPPFLAGS="$BSL_CFLAGS $CPPFLAGS"
      AC_CHECK_HEADER([bsl/mock_bpa/KeyStore.h], [],
        [AC_MSG_ERROR([cannot find bsl/mock_bpa/KeyStore.h])])
      CPPFLAGS="$saved_CPPFLAGS"],
     [AC_MSG_ERROR([bsl_mock_bpa library is required but not found])])
   LDFLAGS="$saved_LDFLAGS"
   LIBS="$saved_LIBS"
   _bsl_requires_private="bsl bsl-sample-pp bsl-default-sc"
   _bsl_libs_private="-lbsl_mock_bpa"

   AC_DEFINE([USING_BSL], [1], [Define to 1 if you have BSL.])

   AS_IF([test "x$BP_PKG_REQUIRES_PRIVATE" = "x"],
     [BP_PKG_REQUIRES_PRIVATE="$_bsl_requires_private"],
     [BP_PKG_REQUIRES_PRIVATE="$BP_PKG_REQUIRES_PRIVATE $_bsl_requires_private"])
   AS_IF([test "x$BP_PKG_LIBS_PRIVATE" = "x"],
     [BP_PKG_LIBS_PRIVATE="$_bsl_libs_private"],
     [BP_PKG_LIBS_PRIVATE="$BP_PKG_LIBS_PRIVATE $_bsl_libs_private"])

   using_bsl=yes])
AM_CONDITIONAL([USING_BSL], [test "x$using_bsl" = "xyes"])

AS_IF([test "x$with_expat" != "xno"],
  [PKG_CHECK_MODULES([EXPAT], [expat],
                     [AC_DEFINE([HAVE_EXPAT], [1], [Use expat])])])

# Check for the TLS 1.3 library tcpclv4 is built against.
tcpclv4_tls_found=
AS_IF([test "x$enable_tcpclv4" = xyes], [
  # OpenSSL speaks TLS 1.3 from 1.1.1 on; the backend asks for 3.0, the
  # oldest release line the distributions still ship.  LibreSSL shares the
  # header names but not the API, and reports itself as older than 3.0.
  AS_IF([test "x$with_tcpclv4_tls" = xopenssl || \
         test "x$with_tcpclv4_tls" = xauto], [
    AS_IF([test "x$OPENSSL_LIBS" != x || test "x$OPENSSL_CFLAGS" != x],
      [tcpclv4_openssl_cflags="$OPENSSL_CFLAGS"
       tcpclv4_openssl_libs="$OPENSSL_LIBS"],
      [AS_IF([test "x$PKG_CONFIG" != x && $PKG_CONFIG --exists openssl],
        [tcpclv4_openssl_cflags=`$PKG_CONFIG --cflags openssl`
         tcpclv4_openssl_libs=`$PKG_CONFIG --libs openssl`],
        [tcpclv4_openssl_cflags=
         tcpclv4_openssl_libs="-lssl -lcrypto"])])
    AC_MSG_CHECKING([for OpenSSL >= 3.0 (TLS 1.3)])
    tcpclv4_save_CPPFLAGS="$CPPFLAGS"
    tcpclv4_save_LIBS="$LIBS"
    CPPFLAGS="$CPPFLAGS $tcpclv4_openssl_cflags"
    LIBS="$tcpclv4_openssl_libs $LIBS"
    AC_LINK_IFELSE(
      [AC_LANG_PROGRAM([[#include <openssl/ssl.h>
#if OPENSSL_VERSION_NUMBER < 0x30000000L || defined(LIBRESSL_VERSION_NUMBER)
#error "OpenSSL is older than 3.0"
#endif
#ifndef TLS1_3_VERSION
#error "OpenSSL was built without TLS 1.3"
#endif
]], [[SSL_CTX *ctx = SSL_CTX_new(TLS_method());
      SSL_CTX_set_ciphersuites(ctx, "TLS_AES_128_GCM_SHA256");
      SSL_CTX_free(ctx);]])],
      [AC_MSG_RESULT([yes])
       TCPCLV4_CFLAGS="$tcpclv4_openssl_cflags"
       TCPCLV4_LIBS="$tcpclv4_openssl_libs"
       tcpclv4_tls_found=openssl],
      [AC_MSG_RESULT([no])])
    CPPFLAGS="$tcpclv4_save_CPPFLAGS"
    LIBS="$tcpclv4_save_LIBS"
    AS_IF([test "x$tcpclv4_tls_found" = x && test "x$with_tcpclv4_tls" = xopenssl],
      [AC_MSG_ERROR([OpenSSL >= 3.0 not found. Install libssl-dev, point at one with OPENSSL_CFLAGS/OPENSSL_LIBS or PKG_CONFIG_PATH, build against GnuTLS with --with-tcpclv4-tls=gnutls, or pass --disable-tcpclv4.])])
  ])

  # GnuTLS speaks TLS 1.3 from 3.6.5 on.
  AS_IF([test "x$tcpclv4_tls_found" = x && \
         { test "x$with_tcpclv4_tls" = xgnutls || test "x$with_tcpclv4_tls" = xauto; }], [
    PKG_CHECK_MODULES([GNUTLS], [gnutls >= 3.6.5],
      [TCPCLV4_CFLAGS="$GNUTLS_CFLAGS"
       TCPCLV4_LIBS="$GNUTLS_LIBS"
       tcpclv4_tls_found=gnutls],
      [AS_IF([test "x$with_tcpclv4_tls" = xgnutls],
         [AC_MSG_ERROR([GnuTLS >= 3.6.5 (TLS 1.3) not found. Install libgnutls28-dev, build against OpenSSL with --with-tcpclv4-tls=openssl, or pass --disable-tcpclv4.])])])
  ])

  # Mbed TLS speaks TLS 1.3 from 3.6 on, and only when the build was
  # configured for it; its pkg-config data says neither, so the headers are
  # asked directly.  3.6.0 will not do: its mbedtls_ssl_setup() refuses a
  # TLS 1.3-only client whose verify mode is optional, as the backend's is,
  # since it judges the peer's certificate itself; 3.6.1 lifted that.
  # tcpclv4 shares one TLS configuration between the handshakes of
  # concurrent sessions, so the threading layer has to be in the build as
  # well - as it is in the usual distribution packages.
  AS_IF([test "x$tcpclv4_tls_found" = x && \
         { test "x$with_tcpclv4_tls" = xmbedtls || test "x$with_tcpclv4_tls" = xauto; }], [
    AS_IF([test "x$MBEDTLS_LIBS" != x || test "x$MBEDTLS_CFLAGS" != x],
      [tcpclv4_mbedtls_cflags="$MBEDTLS_CFLAGS"
       tcpclv4_mbedtls_libs="$MBEDTLS_LIBS"],
      [AS_IF([test "x$PKG_CONFIG" != x && $PKG_CONFIG --exists mbedtls],
        [tcpclv4_mbedtls_cflags=`$PKG_CONFIG --cflags mbedtls mbedx509 mbedcrypto`
         tcpclv4_mbedtls_libs=`$PKG_CONFIG --libs mbedtls mbedx509 mbedcrypto`],
        [tcpclv4_mbedtls_cflags=
         tcpclv4_mbedtls_libs="-lmbedtls -lmbedx509 -lmbedcrypto"])])
    AC_MSG_CHECKING([for Mbed TLS >= 3.6.1 with TLS 1.3 and threading])
    tcpclv4_save_CPPFLAGS="$CPPFLAGS"
    tcpclv4_save_LIBS="$LIBS"
    CPPFLAGS="$CPPFLAGS $tcpclv4_mbedtls_cflags"
    LIBS="$tcpclv4_mbedtls_libs $LIBS"
    AC_LINK_IFELSE(
      [AC_LANG_PROGRAM([[#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#if MBEDTLS_VERSION_NUMBER < 0x03060100
#error "Mbed TLS is older than 3.6.1"
#endif
#ifndef MBEDTLS_SSL_PROTO_TLS1_3
#error "Mbed TLS was built without TLS 1.3"
#endif
#ifndef MBEDTLS_THREADING_C
#error "Mbed TLS was built without the threading layer"
#endif
]], [[mbedtls_ssl_context ssl;
      mbedtls_ssl_init(&ssl);
      mbedtls_ssl_free(&ssl);]])],
      [AC_MSG_RESULT([yes])
       TCPCLV4_CFLAGS="$tcpclv4_mbedtls_cflags"
       TCPCLV4_LIBS="$tcpclv4_mbedtls_libs"
       tcpclv4_tls_found=mbedtls],
      [AC_MSG_RESULT([no])])
    CPPFLAGS="$tcpclv4_save_CPPFLAGS"
    LIBS="$tcpclv4_save_LIBS"
    AS_IF([test "x$tcpclv4_tls_found" = x && test "x$with_tcpclv4_tls" = xmbedtls],
      [AC_MSG_ERROR([Mbed TLS >= 3.6.1, built with MBEDTLS_SSL_PROTO_TLS1_3 and MBEDTLS_THREADING_C, not found. Point at one with MBEDTLS_CFLAGS/MBEDTLS_LIBS or PKG_CONFIG_PATH, build against GnuTLS with --with-tcpclv4-tls=gnutls, or pass --disable-tcpclv4.])])
  ])

  AS_IF([test "x$tcpclv4_tls_found" = x],
    [AC_MSG_ERROR([No TLS 1.3 library found for tcpclv4 (RFC 9174 4.4.3 requires one). Install libssl-dev (OpenSSL >= 3.0), libgnutls28-dev or Mbed TLS >= 3.6.1, or pass --disable-tcpclv4.])])
])
AC_SUBST([TCPCLV4_CFLAGS])
AC_SUBST([TCPCLV4_LIBS])
AM_CONDITIONAL([ENABLE_TCPCLV4], [test "x$enable_tcpclv4" = xyes])
AM_CONDITIONAL([TCPCLV4_TLS_MBEDTLS], [test "x$tcpclv4_tls_found" = xmbedtls])
AM_CONDITIONAL([TCPCLV4_TLS_OPENSSL], [test "x$tcpclv4_tls_found" = xopenssl])

AC_CHECK_LIB(
  [pthread],
  [pthread_create],
  [AM_LDFLAGS="$AM_LDFLAGS -pthread"
   PTHREAD_LIBS="-pthread"
   AC_SUBST([PTHREAD_LIBS])],
  [AC_MSG_ERROR([You need pthread library.]) ]
)

dnl =============================================================
dnl  Robust-mutex support for the SDR transaction lock
dnl =============================================================
dnl  A process-shared PTHREAD_MUTEX_ROBUST mutex lets the SDR
dnl  transaction lock recover deterministically (the next locker
dnl  gets EOWNERDEAD) when a process dies mid-transaction, instead
dnl  of orphaning the lock and wedging the node forever.
dnl
dnl  Gated to Linux, FreeBSD and Solaris by an explicit platform
dnl  allowlist: even on platforms whose libc happens to implement
dnl  robust mutexes (e.g. recent RTEMS) the SDR lock deliberately
dnl  keeps the legacy semaphore path there.  Integrators may force
dnl  the legacy path anywhere with --disable-robust-sdr-lock.
dnl
dnl  This probe is independent of the C11-atomics tier selection
dnl  above; robust mutexes are a POSIX libc feature and do not
dnl  require C11.
dnl =============================================================
AC_ARG_ENABLE([robust-sdr-lock],
  [AS_HELP_STRING([--disable-robust-sdr-lock],
     [Do not use a robust pthread mutex for the SDR transaction lock,
      even where supported; fall back to the legacy semaphore.])],
  [AS_CASE(["$enableval"],
     [yes|no], [],
     [AC_MSG_ERROR([bad value ${enableval} for --enable-robust-sdr-lock])])],
  [enable_robust_sdr_lock="yes"])

# Used for the vendored FEC sources; see tc/*/VERSION.txt.  Optional:
# Solaris Studio spells this -xldscope, so fall back to nothing.
AC_CACHE_CHECK([whether $CC supports -fvisibility=hidden],
  [ac_cv_visibility_hidden],
  [save_CFLAGS="$CFLAGS"
   CFLAGS="$CFLAGS -fvisibility=hidden -Werror"
   AC_COMPILE_IFELSE(
     [AC_LANG_SOURCE([[int fn(void); int fn(void) { return 0; }]])],
     [ac_cv_visibility_hidden=yes],
     [ac_cv_visibility_hidden=no])
   CFLAGS="$save_CFLAGS"])

AS_IF([test "x$ac_cv_visibility_hidden" = xyes],
  [VISIBILITY_HIDDEN_CFLAGS="-fvisibility=hidden"],
  [VISIBILITY_HIDDEN_CFLAGS=""
   AC_MSG_NOTICE([no -fvisibility=hidden; FEC symbols stay visible])])
AC_SUBST([VISIBILITY_HIDDEN_CFLAGS])

# With the flag above, drops unreachable vendored FEC code from the
# binary.  Optional: not every linker has it, so fall back to nothing.
AC_CACHE_CHECK([whether $CC and the linker support --gc-sections],
  [ac_cv_gc_sections],
  [save_CFLAGS="$CFLAGS"
   save_LDFLAGS="$LDFLAGS"
   CFLAGS="$CFLAGS -ffunction-sections -fdata-sections"
   LDFLAGS="$LDFLAGS -Wl,--gc-sections"
   AC_LINK_IFELSE(
     [AC_LANG_SOURCE([[int unused_fn(void) { return 1; }
int main(void) { return 0; }]])],
     [ac_cv_gc_sections=yes],
     [ac_cv_gc_sections=no])
   CFLAGS="$save_CFLAGS"
   LDFLAGS="$save_LDFLAGS"])

AS_IF([test "x$ac_cv_gc_sections" = xyes],
  [GC_SECTIONS_CFLAGS="-ffunction-sections -fdata-sections"
   GC_SECTIONS_LDFLAGS="-Wl,--gc-sections"],
  [GC_SECTIONS_CFLAGS=""
   GC_SECTIONS_LDFLAGS=""
   AC_MSG_NOTICE([no --gc-sections; unreachable FEC code stays in binary])])
AC_SUBST([GC_SECTIONS_CFLAGS])
AC_SUBST([GC_SECTIONS_LDFLAGS])

AC_CACHE_CHECK([whether $CC supports robust process-shared mutexes],
  [ac_cv_robust_mutex],
  [save_LIBS="$LIBS"
   LIBS="$LIBS -pthread"
   AC_LINK_IFELSE(
     [AC_LANG_SOURCE([[
#define _GNU_SOURCE
#include <pthread.h>
int main(void)
{
	pthread_mutexattr_t	attr;
	pthread_mutex_t		mutex;

	if (pthread_mutexattr_init(&attr) != 0) return 1;
	if (pthread_mutexattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) != 0)
		return 1;
	if (pthread_mutexattr_setrobust(&attr, PTHREAD_MUTEX_ROBUST) != 0)
		return 1;
	if (pthread_mutex_init(&mutex, &attr) != 0) return 1;
	(void) pthread_mutex_consistent(&mutex);
	return 0;
}
]])],
     [ac_cv_robust_mutex=yes],
     [ac_cv_robust_mutex=no])
   LIBS="$save_LIBS"])

case $PLATFORM in
  linux|bsd|solaris)
    ion_robust_mutex_platform=yes ;;
  *)
    ion_robust_mutex_platform=no ;;
esac

if test "x$enable_robust_sdr_lock" = xyes \
     && test "x$ac_cv_robust_mutex" = xyes \
     && test "x$ion_robust_mutex_platform" = xyes; then
  ion_robust_mutex=yes
  AC_DEFINE([ION_HAVE_ROBUST_MUTEX],[1],
    [Define to 1 to use a robust process-shared pthread mutex for the
     SDR transaction lock, enabling EOWNERDEAD recovery when a process
     dies mid-transaction.  Gated to Linux, FreeBSD and Solaris.])
  AC_MSG_NOTICE([SDR transaction lock: robust-mutex recovery enabled])
else
  ion_robust_mutex=no
  if test "x$enable_robust_sdr_lock" != xyes; then
    AC_MSG_NOTICE([SDR transaction lock: robust mutex disabled by request])
  elif test "x$ion_robust_mutex_platform" != xyes; then
    AC_MSG_NOTICE([SDR transaction lock: robust mutex not enabled on this platform])
  else
    AC_MSG_NOTICE([SDR transaction lock: robust mutex unsupported by toolchain])
  fi
fi

AM_CONDITIONAL([HAVE_ROBUST_MUTEX], [test "x$ion_robust_mutex" = xyes])

# Check for dynamic linking library and header
AC_CHECK_HEADER([dlfcn.h], [], [
  AC_MSG_ERROR([required header dlfcn.h not found. Please install the appropriate C library development package (e.g., glibc-devel or libc6-dev).])
])
AC_SEARCH_LIBS([dlopen], [dl], [], [
  AC_MSG_ERROR([required function dlopen not found in C library or libdl.])
])

CFLAGS="$ORIGCFLAGS"

AS_IF([test "x$with_mysql" = xyes],
  [PKG_CHECK_MODULES([MYSQL], [mysqlclient],
                     [AC_DEFINE([HAVE_MYSQL], [1], [Use MySQL])])])

AC_CHECK_LIB(
  [ncurses],
  [initscr],
  [AC_SUBST([NCURSES_LIBS], ["-lncurses -lform -lmenu -lpanel"])],
  [AM_COND_IF([ENABLE_NCURSES], AC_MSG_ERROR([You need to install the NCURSES library to build with NCURSES TUI support.  Run configure with --with-ncurses to turn on this feature.]), AC_MSG_WARN([If you wish to use the NCURSES TUI for NM you will need to install the NCURSES library.]))]
)

# Checks for header files.
AC_HEADER_DIRENT

AC_HEADER_SYS_WAIT
AC_CHECK_HEADERS([fcntl.h malloc.h netdb.h netinet/in.h stddef.h stdlib.h string.h sys/ioctl.h sys/param.h sys/socket.h sys/time.h unistd.h])
AC_CHECK_HEADERS([execinfo.h])
AC_SEARCH_LIBS([backtrace], [execinfo], [
  AC_CHECK_FUNCS([backtrace backtrace_symbols])
])

# Check for <time.h> and <sys/time.h>, and whether they can be included together
# This supports older builds while removing obsolete macros
AC_CHECK_HEADERS([time.h sys/time.h])
AC_CACHE_CHECK([can include <time.h> and <sys/time.h> together],
  [ac_cv_time_with_sys_time],
  [AC_COMPILE_IFELSE(
    [AC_LANG_PROGRAM([[#include <time.h>
#include <sys/time.h>]], [[return 0;]])],
    [ac_cv_time_with_sys_time=yes],
    [ac_cv_time_with_sys_time=no])])
if test "$ac_cv_time_with_sys_time" = yes; then
  AC_DEFINE([TIME_WITH_SYS_TIME],[1],
            [Define if <time.h> and <sys/time.h> can be included together])
fi


AC_C_CONST
AC_TYPE_SIZE_T

AC_STRUCT_TM
AC_TYPE_UID_T

# Checks for library functions.
# commented out library functions that should exist everywhere.
# otherwise, autoconf insisted that malloc.c, mktime.c were included in distro...
AC_FUNC_FORK
#AC_PROG_GCC_TRADITIONAL
#AC_FUNC_MALLOC
#AC_FUNC_MEMCMP
#AC_FUNC_MKTIME
#AC_FUNC_SELECT_ARGTYPES

#AC_FUNC_STAT
#AC_FUNC_STRFTIME
AC_CHECK_FUNCS([alarm ftruncate getcwd gethostbyaddr gethostbyname gethostname gettimeofday memset mkdir mkfifo rmdir select socket strcasecmp strchr strerror strncasecmp])

AC_CACHE_CHECK([for x86 SSE4.2 CRC-32C acceleration], [ion_cv_x86_crc32c],
  [AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#include <nmmintrin.h>
__attribute__((target("sse4.2")))
static unsigned ion_probe(unsigned c, unsigned char b)
{
	return _mm_crc32_u8(c, b);
}
]], [[
	(void) __builtin_cpu_supports("sse4.2");
	(void) ion_probe(0, 0);
]])], [ion_cv_x86_crc32c=yes], [ion_cv_x86_crc32c=no])])
AS_IF([test "x$ion_cv_x86_crc32c" = xyes],
  [AC_DEFINE([ION_HAVE_X86_CRC32C], [1],
    [Define to 1 if the compiler supports the x86 SSE4.2 CRC-32C intrinsic, the target function attribute, and __builtin_cpu_supports.])])

AC_CACHE_CHECK([for x86 64-bit CRC-32C intrinsic], [ion_cv_x86_crc32c_u64],
  [AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#include <nmmintrin.h>
__attribute__((target("sse4.2")))
static unsigned long long ion_probe(unsigned long long c, unsigned long long v)
{
	return _mm_crc32_u64(c, v);
}
]], [[
	(void) ion_probe(0, 0);
]])], [ion_cv_x86_crc32c_u64=yes], [ion_cv_x86_crc32c_u64=no])])
AS_IF([test "x$ion_cv_x86_crc32c_u64" = xyes],
  [AC_DEFINE([ION_HAVE_X86_CRC32C_U64], [1],
    [Define to 1 if the x86 64-bit crc32 intrinsic _mm_crc32_u64 is available.])])

AC_CACHE_CHECK([for x86 PCLMULQDQ CRC-16 acceleration], [ion_cv_x86_pclmul],
  [AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#include <emmintrin.h>
#include <wmmintrin.h>
__attribute__((target("sse2,pclmul")))
static int ion_probe(void)
{
	__m128i a = _mm_setzero_si128();
	return _mm_cvtsi128_si32(_mm_clmulepi64_si128(a, a, 0x00));
}
]], [[
	(void) __builtin_cpu_supports("pclmul");
	(void) ion_probe();
]])], [ion_cv_x86_pclmul=yes], [ion_cv_x86_pclmul=no])])
AS_IF([test "x$ion_cv_x86_pclmul" = xyes],
  [AC_DEFINE([ION_HAVE_X86_CRC16_CLMUL], [1],
    [Define to 1 if the compiler supports the x86 SSE2+PCLMULQDQ intrinsics, the target function attribute, and __builtin_cpu_supports.])])

dnl  GCC spells the AArch64 CRC feature "+crc", Clang "crc"; probe both.
AC_CACHE_CHECK([for AArch64 CRC32 target attribute], [ion_cv_arm_crc_tgt],
  [ion_cv_arm_crc_tgt=no
   AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#include <arm_acle.h>
__attribute__((target("+crc")))
static unsigned ion_probe(unsigned c, unsigned long long v)
{
	return __crc32cd(c, v);
}
]], [[
	(void) ion_probe(0, 0);
]])], [ion_cv_arm_crc_tgt='"+crc"'],
   [AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#include <arm_acle.h>
__attribute__((target("crc")))
static unsigned ion_probe(unsigned c, unsigned long long v)
{
	return __crc32cd(c, v);
}
]], [[
	(void) ion_probe(0, 0);
]])], [ion_cv_arm_crc_tgt='"crc"'])])])
AS_IF([test "x$ion_cv_arm_crc_tgt" != xno],
  [AC_DEFINE([ION_HAVE_ARM_CRC], [1],
    [Define to 1 if the compiler supports AArch64 CRC32 intrinsics and the target function attribute.])
   AC_DEFINE_UNQUOTED([ION_ARM_TGT_CRC], [$ion_cv_arm_crc_tgt],
    [Target attribute string selecting the AArch64 CRC extension.])])

dnl  GCC spells the AArch64 crypto feature "+crypto", Clang "aes".
AC_CACHE_CHECK([for AArch64 PMULL target attribute], [ion_cv_arm_pmull_tgt],
  [ion_cv_arm_pmull_tgt=no
   AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#include <arm_neon.h>
__attribute__((target("+crypto")))
static unsigned long long ion_probe(void)
{
	poly128_t p = vmull_p64((poly64_t) 1, (poly64_t) 1);
	return vgetq_lane_u64(vreinterpretq_u64_p128(p), 0);
}
]], [[
	(void) ion_probe();
]])], [ion_cv_arm_pmull_tgt='"+crypto"'],
   [AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[
#include <arm_neon.h>
__attribute__((target("aes")))
static unsigned long long ion_probe(void)
{
	poly128_t p = vmull_p64((poly64_t) 1, (poly64_t) 1);
	return vgetq_lane_u64(vreinterpretq_u64_p128(p), 0);
}
]], [[
	(void) ion_probe();
]])], [ion_cv_arm_pmull_tgt='"aes"'])])])
AS_IF([test "x$ion_cv_arm_pmull_tgt" != xno],
  [AC_DEFINE([ION_HAVE_ARM_PMULL], [1],
    [Define to 1 if the compiler supports AArch64 PMULL intrinsics and the target function attribute.])
   AC_DEFINE_UNQUOTED([ION_ARM_TGT_PMULL], [$ion_cv_arm_pmull_tgt],
    [Target attribute string selecting the AArch64 PMULL/crypto extension.])])

AC_CHECK_HEADERS([sys/auxv.h asm/hwcap.h sys/sysctl.h])
AC_CHECK_FUNCS([getauxval sysctlbyname])

#Write AM_* flag variables
AC_SUBST([AM_LDFLAGS],"$AM_LDFLAGS")
AC_SUBST([AM_CPPFLAGS])
AC_SUBST([AM_CFLAGS],"$AM_CFLAGS")
AC_SUBST([AM_LIBTOOLFLAGS],"$AM_LIBTOOLFLAGS")
AC_SUBST([BP_PKG_REQUIRES_PRIVATE])
AC_SUBST([BP_PKG_LIBS_PRIVATE])
AC_SUBST([PKG_CONFIG_CFLAGS])
AC_SUBST([CRYPTO_LIBS],"$CRYPTO_LIBS")
AM_CONDITIONAL([LINUX_BUILD], [test "x$PLATFORM" = "xlinux"])
AM_CONDITIONAL([SOLARIS_STUDIO_CC], [test "$BUILD_32_ON_64_SOLARIS" = "1"])
AM_CONDITIONAL([SOLARIS], [test "$build_solaris" = "yes"])

#Output!
AC_CONFIG_FILES([Makefile])
AC_CONFIG_FILES([ion.pc])

dnl ===============================================================
dnl  Autogenerate explicit man‑page rules (no GNU % rules)
dnl ===============================================================

dnl ---- helper macro --------------------------------------------
m4_define([ADD_PODMAN],[
  AC_CONFIG_COMMANDS([$1/doc/podman.mk],[
    AS_MKDIR_P([$1/doc])
    $srcdir/generate-podman-rules.sh $srcdir $1 > $1/doc/podman.mk
  ],[srcdir=$srcdir])
])dnl -------------------------------------------------------------


dnl ---------- Always‑built sub‑modules ----------------------------
ADD_PODMAN(ici)
ADD_PODMAN(ltp)
ADD_PODMAN(dgr)
ADD_PODMAN(nm)
ADD_PODMAN(bpv7)
ADD_PODMAN(tc)
ADD_PODMAN(ams)
ADD_PODMAN(cfdp)
ADD_PODMAN(bss)
ADD_PODMAN(dtpc)
ADD_PODMAN(restart)

dnl ===============================================================
dnl  Ensure required included *.mk files exist (POSIX make needs them)
dnl ===============================================================
AC_CONFIG_COMMANDS([podman-stubs], [
  for f in \
    ici/doc/podman.mk ltp/doc/podman.mk dgr/doc/podman.mk \
    nm/doc/podman.mk bpv7/doc/podman.mk tc/doc/podman.mk \
    ams/doc/podman.mk cfdp/doc/podman.mk bss/doc/podman.mk \
    dtpc/doc/podman.mk restart/doc/podman.mk; do
    test -f "$f" || echo "# stub" > "$f"
  done
])

dnl ===============================================================
dnl  Configuration Summary
dnl ===============================================================

AS_IF([test "x$using_bsl" = "xyes"],
  [native_bpsec_status="no"],
  [native_bpsec_status="yes (default)"])

AC_MSG_NOTICE([
========================================================================
ION Configuration Summary
========================================================================

  Bundle Protocol Version: BPv7

  BPSec Implementation:
    BSL (Bundle Protocol Security Library):  ${using_bsl:-no}
    Native ION BPSec:                        ${native_bpsec_status}

  Optional Convergence Layers:
    DGR (Datagram Retransmission):           ${enable_dgr:-no}
    IMC (Interplanetary Multicast):          ${enable_imc:-no}
    TCPCLv4:                                 ${enable_tcpclv4:-no}${tcpclv4_tls_found:+ (TLS: $tcpclv4_tls_found)}

  Optional Protocols:
    DTPC (Delay Tolerant Payload Conditioning): ${enable_dtpc:-no}
    TC (Trusted Collective TCA/TCC):            ${enable_tc:-no}

  Security:
    Crypto Library:                          ${CRYPTO_MBEDTLS:-no (NULL suites)}

  To enable BSL:    ./configure --with-bsl
  To disable DGR:   ./configure --disable-dgr
  To disable DTPC:  ./configure --disable-dtpc
  To disable TC:    ./configure --disable-tc

========================================================================
])

AC_OUTPUT

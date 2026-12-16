dnl
dnl Copyright (C) 2010. See COPYRIGHT in top-level directory.
dnl

AC_PREREQ(2.62)

AC_INIT([armci],[0.1])
AC_CONFIG_AUX_DIR(m4)
AC_CONFIG_MACRO_DIR(m4)
AM_INIT_AUTOMAKE([-Wall -Werror foreign 1.11 color-tests parallel-tests subdir-objects])

LT_PREREQ([2.2.6])

## Bug in libtool adds -O2 and -g by default
if test ! -z "$MPICC" ; then
   CC=$MPICC
   export CC
fi
PAC_PUSH_FLAG(CFLAGS)
AC_PROG_CC(mpicc)
AM_PROG_CC_C_O

# C++ is used internally (src/gmr_registry.cc); the ABI is plain C.
# If the user did not choose a C++ compiler, derive it from the C compiler:
# mpicc.mpich -> mpicxx.mpich, mpicc -> mpicxx, etc.  Using a bare mpicxx
# with a different mpicc silently mixes two MPI implementations.
if test -z "$CXX" ; then
  armci_cc_base=`basename "$CC"`
  armci_cc_dir=`dirname "$CC"`
  case "$armci_cc_base" in
    *mpicc*)
      for armci_cxx_name in `echo "$armci_cc_base" | sed 's/mpicc/mpicxx/'` `echo "$armci_cc_base" | sed 's/mpicc/mpic++/'` ; do
        if test "$armci_cc_dir" != "." ; then armci_cxx_try="$armci_cc_dir/$armci_cxx_name" ; else armci_cxx_try=$armci_cxx_name ; fi
        if which "$armci_cxx_try" >/dev/null 2>&1 ; then
          CXX=$armci_cxx_try
          AC_MSG_NOTICE([using C++ compiler $CXX to match $CC])
          break
        fi
      done ;;
  esac
fi
AC_PROG_CXX([mpicxx])


# The C++ code uses only the language, not the C++ runtime library, so that
# C programs can link against libarmci without it.  That needs RTTI and
# exceptions to be off (vtables would otherwise reference the runtime).
AC_LANG_PUSH([C++])
ARMCI_CXXFLAGS=
for flag in "-fno-rtti -fno-exceptions" "--no_rtti --no_exceptions" ; do
  AC_MSG_CHECKING([whether $CXX accepts $flag])
  armci_save_CXXFLAGS=$CXXFLAGS
  CXXFLAGS="$CXXFLAGS $flag"
  AC_COMPILE_IFELSE([AC_LANG_PROGRAM([[struct A { virtual int f() { return 1; } };]],
                                     [[A a; return a.f() - 1;]])],
                    [AC_MSG_RESULT([yes]); ARMCI_CXXFLAGS=$flag],
                    [AC_MSG_RESULT([no])])
  CXXFLAGS=$armci_save_CXXFLAGS
  test -n "$ARMCI_CXXFLAGS" && break
done
AC_LANG_POP([C++])
AC_SUBST([ARMCI_CXXFLAGS])

# Some C++ compilers (e.g. nvc++) still emit RTTI for classes with virtual
# functions whatever the flags.  Find out whether a C program can link such an
# object as it is, and if not, which C++ runtime library to add.
AC_MSG_CHECKING([for the C++ runtime library needed by C programs])
cat > conftest_rt.cc <<_ACEOF
#include <list>
struct A { virtual int f() { return 1; } };
struct B : A { virtual int f() { return 2; } };
static B b;
extern "C" int armci_cxx_probe(int n) {
  std::list<int> l;
  for (int i = 0; i < n; i++) l.push_back(i);
  A *a = &b;
  return (int) l.size() + a->f();
}
_ACEOF
ARMCI_CXXLIBS=unknown
if $CXX $CXXFLAGS $ARMCI_CXXFLAGS -c conftest_rt.cc -o conftest_rt.$OBJEXT 2>&AS_MESSAGE_LOG_FD; then
  armci_save_LIBS=$LIBS
  AC_LANG_PUSH([C])
  for armci_rt in "" "-lstdc++" "-lc++" ; do
    LIBS="conftest_rt.$OBJEXT $armci_rt $armci_save_LIBS"
    AC_LINK_IFELSE([AC_LANG_PROGRAM([[int armci_cxx_probe(int);]], [[return armci_cxx_probe(1) - 1;]])],
                   [ARMCI_CXXLIBS=$armci_rt; break])
  done
  AC_LANG_POP([C])
  LIBS=$armci_save_LIBS
fi
rm -f conftest_rt.cc conftest_rt.$OBJEXT
if test "x$ARMCI_CXXLIBS" = "xunknown"; then
  AC_MSG_RESULT([unknown])
  AC_MSG_ERROR([C programs cannot link objects built by $CXX (even with -lstdc++ or -lc++), so this C++ compiler is not supported; set CXX to another one (e.g. mpicxx wrapping g++ or clang++)])
elif test -z "$ARMCI_CXXLIBS"; then
  AC_MSG_RESULT([none])
else
  AC_MSG_RESULT([$ARMCI_CXXLIBS])
fi
# libtool does not record it in libarmci.la, so add it to LIBS for every link
# in this package (programs that link libarmci elsewhere need it too).
LIBS="$LIBS $ARMCI_CXXLIBS"
AC_SUBST([ARMCI_CXXLIBS])

# Check that the C and C++ compilers use the same MPI: build one C and one
# C++ object that both call MPI, and link them together with the C compiler.
# Objects built against different MPI implementations will not link.
AC_MSG_CHECKING([whether C and C++ MPI objects link together with $CC])
rm -f conftest_c.$OBJEXT conftest_cxx.$OBJEXT
cat > conftest_c.c <<_ACEOF
#include <mpi.h>
int armci_c_side(int *argc, char ***argv) { return MPI_Init(argc, argv); }
_ACEOF
cat > conftest_cxx.cc <<_ACEOF
#define OMPI_SKIP_MPICXX 1
#define MPICH_SKIP_MPICXX 1
#include <mpi.h>
extern "C" int armci_c_side(int *, char ***);
extern "C" int armci_cxx_side(void) { int r; MPI_Comm_rank(MPI_COMM_WORLD, &r); return r; }
_ACEOF
cat > conftest_main.c <<_ACEOF
#include <mpi.h>
int armci_c_side(int *, char ***);
int armci_cxx_side(void);
int main(int argc, char **argv) { armci_c_side(&argc, &argv); int r = armci_cxx_side(); MPI_Finalize(); return r; }
_ACEOF
if $CC $CFLAGS $CPPFLAGS -c conftest_c.c -o conftest_c.$OBJEXT >&AS_MESSAGE_LOG_FD 2>&1 && \
   $CXX $CXXFLAGS $ARMCI_CXXFLAGS $CPPFLAGS -c conftest_cxx.cc -o conftest_cxx.$OBJEXT >&AS_MESSAGE_LOG_FD 2>&1 && \
   $CC $CFLAGS $CPPFLAGS conftest_main.c conftest_c.$OBJEXT conftest_cxx.$OBJEXT -o conftest_link$EXEEXT $LDFLAGS $LIBS >&AS_MESSAGE_LOG_FD 2>&1 ; then
  AC_MSG_RESULT([yes])
else
  AC_MSG_RESULT([no])
  AC_MSG_ERROR([$CC and $CXX appear to use different MPI implementations; set CXX to the MPI C++ wrapper matching $CC])
fi
rm -f conftest_c.* conftest_cxx.* conftest_main.* conftest_link$EXEEXT

# automake 1.12 seems to require this, but automake 1.11 doesn't recognize it
# must come before LT_INIT
m4_ifdef([AM_PROG_AR],[AM_PROG_AR])

LT_INIT(disable-shared)
PAC_POP_FLAG(CFLAGS)

## Non-verbose make
m4_ifdef([AM_SILENT_RULES], [AM_SILENT_RULES([yes])])

## Version checks
if test -s "$srcdir/ARMCIMPI_VERSION" ; then
    . $srcdir/ARMCIMPI_VERSION
else
    AC_MSG_ERROR([Version information not found. Configuration aborted.])
fi
ARMCI_VERSION=${PACKAGE_VERSION}
export ARMCI_VERSION

# ABI version
AC_SUBST(libarmci_abi_version)

# Release version
# Produce a numeric version assuming the following format:
# Version: [MAJ].[MIN].[REV][EXT][EXT_NUMBER]
# Example: 1.0.7rc1 has
#          MAJ = 1
#          MIN = 0
#          REV = 7
#          EXT = rc
#          EXT_NUMBER = 1
#
# Converting to numeric version will convert EXT to a format number:
#          ALPHA (a) = 0
#          BETA (b)  = 1
#          RC (rc)   = 2
#          PATCH (p) = 3
# Regular releases are treated as patch 0
#
# Numeric version will have 1 digit for MAJ, 2 digits for MIN,
# 2 digits for REV, 1 digit for EXT and 2 digits for EXT_NUMBER.
changequote(<<,>>)
V1=`expr $ARMCI_VERSION : '\([0-9]*\)\.[0-9]*\.*[0-9]*[a-zA-Z]*[0-9]*'`
V2=`expr $ARMCI_VERSION : '[0-9]*\.\([0-9]*\)\.*[0-9]*[a-zA-Z]*[0-9]*'`
V3=`expr $ARMCI_VERSION : '[0-9]*\.[0-9]*\.*\([0-9]*\)[a-zA-Z]*[0-9]*'`
V4=`expr $ARMCI_VERSION : '[0-9]*\.[0-9]*\.*[0-9]*\([a-zA-Z]*\)[0-9]*'`
V5=`expr $ARMCI_VERSION : '[0-9]*\.[0-9]*\.*[0-9]*[a-zA-Z]*\([0-9]*\)'`
changequote([,])

if test "$V2" -le 9 ; then V2=0$V2 ; fi
if test "$V3" = "" ; then V3=0; fi
if test "$V3" -le 9 ; then V3=0$V3 ; fi
if test "$V4" = "a" ; then
    V4=0
elif test "$V4" = "b" ; then
    V4=1
elif test "$V4" = "rc" ; then
    V4=2
elif test "$V4" = "" ; then
    V4=3
    V5=0
elif test "$V4" = "p" ; then
    V4=3
fi
if test "$V5" -le 9 ; then V5=0$V5 ; fi

ARMCI_NUMVERSION=`expr $V1$V2$V3$V4$V5 + 0`
AC_SUBST(ARMCI_NUMVERSION)
AC_SUBST(ARMCI_VERSION)

AC_CONFIG_HEADER(src/armciconf.h)
AH_TOP([/* -*- Mode: C; c-basic-offset:4 ; -*- */
/*
 *  (C) 2010 by Argonne National Laboratory.
 *      See COPYRIGHT in top-level directory.
 */
#ifndef _ARMCICONF_H_
#define _ARMCICONF_H_
])
AH_BOTTOM([#endif /* _ARMCICONF_H_ */])

PAC_ARG_STRICT
PAC_CC_FUNCTION_NAME_SYMBOL

## Error checking functionality
#AC_ARG_ENABLE(error-checking,
	#AC_HELP_STRING([--enable-error-checking],[Enable error checking functionality]),
	#enable_error_checking=$enableval,
	#enable_error_checking=yes)
#if test "$enable_error_checking" = "yes" ; then
   #AC_DEFINE(ERROR_CHECKING,1,[Define if error checking is enabled])
#fi

## Check if __VA_ARGS__ is defined by the compiler
PAC_C_MACRO_VA_ARGS

## const and restrict
AC_C_CONST
AC_C_RESTRICT

## Check for C99
AC_PROG_CC_C99
if test "$ac_cv_prog_cc_c99" = "no" ; then
   AC_ERROR([C99 not supported by the compiler])
fi

AC_CHECK_HEADERS([execinfo.h string.h strings.h stdint.h stdbool.h inttypes.h unistd.h errno.h time.h sys/time.h])
AC_TYPE_UINT8_T

# asynchronous progress
AC_ARG_WITH(progress,
            AC_HELP_STRING([--with-progress],[Enable asynchronous progress.]),
            [use_progress=$withval],
            [use_progress=yes])
AC_MSG_CHECKING(Asynchronous progress support)
AC_MSG_RESULT($use_progress)
if test "x$use_progress" != "xno"; then
    AC_DEFINE(ENABLE_PROGRESS,1,[Defined when asynchronous progress is enabled])
    AX_PTHREAD([AC_DEFINE(HAVE_PTHREADS,1,[Defined when Pthread library is detected])])
    CFLAGS="$CFLAGS $PTHREAD_CFLAGS"
    LIBS="$PTHREAD_LIBS $LIBS"
    AC_CHECK_FUNC([usleep], [AC_DEFINE([HAVE_USLEEP], [1], [Define if usleep exists.])])
    AC_CHECK_FUNC([nanosleep], [AC_DEFINE([HAVE_NANOSLEEP], [1], [Define if nanosleep exists.])])
fi

## MEMKIND support
AC_ARG_WITH(memkind,
            AC_HELP_STRING([--with-memkind],[Enable MEMKIND library]),
            [use_memkind=$withval],
            [use_memkind=no])
AC_MSG_CHECKING(MEMKIND support)
AC_MSG_RESULT($use_memkind)
if test "x$use_memkind" != "xno"; then
    if test "x$use_memkind" = "x"; then
        AC_CHECK_HEADERS([memkind.h])
        LIBS="$LIBS -lmemkind"
        AC_CHECK_FUNCS([memkind_destroy_kind], [have_memkind_destroy_kind=yes], [have_memkind_destroy_kind=no])
    else
        CPPFLAGS="$CPPFLAGS -I$use_memkind/include"
        AC_CHECK_HEADERS([memkind.h])
        LIBS="-L$use_memkind/lib -lmemkind $LIBS"
        AC_CHECK_FUNCS([memkind_destroy_kind], [have_memkind_destroy_kind=yes], [have_memkind_destroy_kind=no])
    fi
    if test "x$have_memkind_destroy_kind" = "xno"; then
        AC_MSG_ERROR([Your MEMKIND library version is too old and lacks memkind_destroy_kind.  Please install a newer version.])
    fi
fi

## Debugging support
AC_ARG_ENABLE(g, AC_HELP_STRING([--enable-g],[Enable Debugging]),
                 [ debug=$enableval ],
                 [ debug=no ])
AC_MSG_CHECKING(debugging support)
AC_MSG_RESULT($debug)
if test "$debug" = "yes"; then
   CFLAGS="$CFLAGS -g -O0"
fi

## Safety checks
AC_ARG_ENABLE(safety-checks, AC_HELP_STRING([--disable-safety-checks],[Disable safety checks for better performance]),
                 [ safety_enabled=$enableval ],
                 [ safety_enabled=yes ])
AC_MSG_CHECKING(whether safety checks are enabled)
AC_MSG_RESULT($safety_enabled)
if test "$safety_enabled" = "no"; then
   AC_DEFINE(NO_SEATBELTS,1,[Defined when safety checks are disabled])
fi

## ARMCI Groups
AC_ARG_ENABLE(armci-group, AC_HELP_STRING([--enable-armci-group],[Enable ARMCI subset-collective group formation]),
                 [ armci_group_enabled=$enableval ],
                 [ armci_group_enabled=no ])
AC_MSG_CHECKING(whether ARMCI subset-collective group formation is enabled)
AC_MSG_RESULT($armci_group_enabled)
if test "$armci_group_enabled" = "yes"; then
   AC_DEFINE(ARMCI_GROUP,1,[Defined when ARMCI subset-collective group formation is enabled])
fi

# Check for support for weak symbols.
AC_ARG_ENABLE(weak-symbols, AC_HELP_STRING([--enable-weak-symbols],
                 [Use weak symbols to implement PARMCI routines (default)]),,
                 enable_weak_symbols=yes)
if test $enable_weak_symbols = yes ; then
    # Turn off weak symbols if they aren't available
    PAC_PROG_C_WEAK_SYMBOLS(,enable_weak_symbols=no)
fi
if test $enable_weak_symbols = "yes" ; then
    AC_DEFINE(USE_WEAK_SYMBOLS,1,[Define if weak symbols should be used])
    # Check for the ability to support multiple weak symbols
    if test "$pac_cv_prog_c_weak_symbols" = "pragma weak" ; then
       PAC_PROG_C_MULTIPLE_WEAK_SYMBOLS(AC_DEFINE(HAVE_MULTIPLE_PRAGMA_WEAK,1,[Define if multiple weak symbols may be defined]))
    fi
fi

## Documentation
AC_PATH_PROG([DOXYGEN],[doxygen],,$PATH)
AC_SUBST(DOXYGEN)

AC_SUBST(top_srcdir)

## Final output
AC_OUTPUT(Makefile)

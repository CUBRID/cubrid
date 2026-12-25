#!/bin/bash
#
#  Copyright 2008 Search Solution Corporation
#  Copyright 2016 CUBRID Corporation
# 
#   Licensed under the Apache License, Version 2.0 (the "License");
#   you may not use this file except in compliance with the License.
#   You may obtain a copy of the License at
# 
#       http://www.apache.org/licenses/LICENSE-2.0
# 
#   Unless required by applicable law or agreed to in writing, software
#   distributed under the License is distributed on an "AS IS" BASIS,
#   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#   See the License for the specific language governing permissions and
#   limitations under the License.
# 
#

# Build and package script for CUBRID
# Requirements
# - Bash shell
# - Build tool - cmake, gcc
# - Utils - GNU tar, git, ...

# scrtip directory
script_dir=$(dirname $(readlink -f $0))

# variables for options
build_target="x86_64"
build_mode="release"
build_generator="ninja"
source_dir=`pwd`
default_java_dir="/usr/lib/jvm/java"
java_dir=""
configure_options=""
compiler=""
# CCI_XA (distributed transaction / XA) support is enabled by default.
# Disable it with: -x off
support_xa="true"

# if you turn on the unit test of memory monitor
# configure_options="-DUNIT_TEST_MEMORY_MONITOR=ON" or "-DUNIT_TESTS=ON"
# default build_dir = "$source_dir/build_${build_target}_${build_mode}"
build_dir=""
prefix_dir=""
output_dir=""
build_args="all"
default_packages="all"
packages=""
print_version_only=0

# variables
product_name="CUBRID"
product_name_lower=$(echo $product_name | tr '[:upper:]' '[:lower:]')
version=""
last_checking_msg=""
output_packages=""
without_cmserver=""
without_jdbc="false"
with_cci="true"

function print_check ()
{
  [ "$print_version_only" -eq 1 ] && return
  echo ""
  last_checking_msg="$@"
  echo "  $last_checking_msg..."
}

function print_result ()
{
  [ "$print_version_only" -eq 1 ] && return
  [ -n "$last_checking_msg" ] && echo -n "  "
  echo "  [$@] $last_checking_msg."
  last_checking_msg=""
}

function print_info ()
{
  [ "$print_version_only" -eq 1 ] && return
  [ -n "$last_checking_msg" ] && echo -n "  "
  echo "  [INFO] $@"
}

function print_error ()
{
  echo ""
  echo "  [ERROR] $@"
}

function print_fatal ()
{
  echo ""
  echo "  [FATAL] $@"
  echo ""
  echo "[`date +'%F %T'`] QUITTING..."
  echo ""
  exit 1
}


function build_initialize ()
{
  # check for source dir
  print_check "Checking for root source path [$source_dir]"
  if [ -d $source_dir -a -d $source_dir/src ]
  then
    print_result "OK"
  else
    print_fatal "Root path for source is not valid"
  fi

  # check Git
  print_check "Checking for Git"
  which_git=$(which git)
  [ $? -eq 0 ] && print_info "$which_git" || print_fatal "Git not found"
  print_result "OK"

  # check version
  print_check "Checking VERSION"
  # the same version the CMake build resolves at build time (CBRD-28253)
  version=$(bash $source_dir/cmake/build-version.sh resolve $source_dir) || print_fatal "Could not resolve the version"
  print_info "version: $version"

  if [ $print_version_only -eq 1 ]; then
    echo $version
    exit 0
  fi

  print_result "OK"
}


function build_clean ()
{
  print_check "Cleaning packaging directory"
  if [ -d $prefix_dir ]; then
    if [ "$prefix_dir" = "/" ]; then
      print_fatal "Do not set root dir as install directory"
    fi
    
    print_info "All files in $prefix_dir is removing"
    rm -rf $prefix_dir/*
  fi
  print_result "OK"

  print_check "Cleaning build directory"
  if [ -d $build_dir ]; then
    if [ "$build_dir" = "/" ]; then
      print_fatal "Do not set root dir as build directory"
    fi

    if [ $build_dir -ef $source_dir ]; then
      [ -f "$build_dir/Makefile" ] && cmake --build $build_dir --target clean
    else
      print_info "All files in $build_dir is removing"
      rm -rf $build_dir/*
    fi
  fi

  if [ -f $source_dir/cubrid-cci/BUILD_NUMBER ]; then
    if [ -f $source_dir/cubrid-cci/CCI-VERSION-DIST ]; then
      rm $source_dir/cubrid-cci/CCI-VERSION-DIST
    fi
  fi

  print_result "OK"
}


function set_compiler_env() {
  # Setup compiler environment variables based on chosen compiler
  print_check "Setting up compiler environment"
  if [ -z "$compiler" ] || [ "$compiler" = "gcc" ]; then
    # Default GCC settings
    print_info "Using default GCC compiler"
    export CC="gcc"
    export CXX="g++"
    # No special flags needed for gcc
  elif [[ "$compiler" =~ ^clang[0-9]*$ ]]; then
    # Extract version if specified (e.g., clang14 -> 14)
    if [[ "$compiler" =~ ^clang([0-9]+)$ ]]; then
      clang_version="${BASH_REMATCH[1]}"
      print_info "Using Clang version $clang_version"
      export CC="clang-$clang_version"
      export CXX="clang++-$clang_version"
    else
      # Use default clang
      print_info "Using default Clang compiler"
      export CC="clang"
      export CXX="clang++"
    fi
    # Silence the few Clang-only diagnostics that the C-compiled-as-C++ sources trip on.
    # NOTE: never add -w here. It disables every warning enabled afterwards,
    # including -Werror=format-security set by CMakeLists.txt.
    export CFLAGS="${CFLAGS:+$CFLAGS }-Wno-int-conversion -Wno-implicit-function-declaration"
    export CXXFLAGS="${CXXFLAGS:+$CXXFLAGS }-Wno-c++11-narrowing -Wno-non-pod-varargs"
  else
    print_fatal "Unknown compiler for -C option: $compiler"
  fi
  print_result "OK"
}


function build_configure ()
{
  # configure with target and options
  print_check "Preparing build directory"
  if [ ! -d $build_dir ]; then
    mkdir -p $build_dir
  fi
  print_result "OK"

  # Set up compiler environment variables if specified
  if [ -n "$compiler" ]; then
    set_compiler_env
  fi

  print_check "Checking CCI directory"
  if [ ! -d "$source_dir/cubrid-cci" -o ! -d "$source_dir/cubrid-cci/src" ]; then
    print_check "CCI source path does not exist. It must be built for dblink"
    if [ -d $source_dir/.git/modules/cubrid-cci ]; then
      git submodule deinit -f cubrid-cci
    fi
    git submodule init cubrid-cci
    git submodule update cubrid-cci
  fi
  configure_options="$configure_options -DWITH_CCI=true"

  print_check "Checking manager server directory"
  if [ ! -d "$source_dir/cubridmanager" -o ! -d "$source_dir/cubridmanager/server" ]; then
    without_cmserver="true"
    print_error "Manager server source path does not exist. It will not be built"
  else
    if [ "$with_cci" = "false" ]; then
      print_error "Manager server source path exists, but Manager server requires cci header, It will not be built"
    fi
  fi

  print_check "Checking JDBC directory"
  if [ ! -d "$source_dir/cubrid-jdbc" -o ! -d "$source_dir/cubrid-jdbc/src" ]; then
    without_jdbc="true"
    print_error "JDBC source path does not exist. It will not be built"
  fi

  print_check "Setting environment variables"
  if [ "x$java_dir" != "x" ]; then
    export JAVA_HOME="$java_dir"
  elif [ "x$JAVA_HOME" = "x" ]; then
    export JAVA_HOME="$default_java_dir"
  fi
  export PATH="$JAVA_HOME/bin:$PATH"
  print_result "OK"

  print_check "Prepare configure options"
  # set up prefix
  configure_prefix="-DCMAKE_INSTALL_PREFIX=$prefix_dir"

  # set up target
  case "$build_target" in
    x86_64);;
    *)
      print_fatal "Target machine [$build_target] is not a valid target machine" ;;
  esac

  # set up build mode
  case "$build_mode" in
    release)
      configure_options="$configure_options -DCMAKE_BUILD_TYPE=RelWithDebInfo" ;;
    debug)
      configure_options="$configure_options -DCMAKE_BUILD_TYPE=Debug" ;;
    optdebug)
      configure_options="$configure_options -DCMAKE_BUILD_TYPE=OptDebug" ;;
    coverage)
      configure_options="$configure_options -DCMAKE_BUILD_TYPE=Coverage" ;;
    profile)
      configure_options="$configure_options -DCMAKE_BUILD_TYPE=Profile" ;;
    *)
      print_fatal "Build mode [$build_mode] is not a valid build mode" ;;
  esac
  print_result "OK"

  print_check "Configuring [with -DSUPPORT_XA=$support_xa $configure_options]"
  if [ "$(readlink -f $build_dir/..)" = "$source_dir" ]; then
    configure_dir=".."
  else
    configure_dir="$source_dir"
  fi

  generate_opt=""
  if [ "$build_generator" = "ninja" ]; then
    generate_opt="-G Ninja"
  fi
	
  cmake -E chdir $build_dir cmake $configure_prefix -DSUPPORT_XA=$support_xa $configure_options $source_dir $generate_opt

  [ $? -eq 0 ] && print_result "OK" || print_fatal "Configuring failed"
}


function build_compile ()
{
  # make
  print_check "Building"
  # Add '-j' into MAKEFLAGS environment variable to specify the number of compile jobs to run simultaneously
  if [ -n "$MAKEFLAGS" -a -z "${MAKEFLAGS##*-j*}" ]; then
    # Append '-l<num of cpu>' option into MAKEFLAGS if the '-j' option exists
    NPROC=$(grep -c '^processor' /proc/cpuinfo)
    export MAKEFLAGS="$MAKEFLAGS -l$NPROC"
  fi
  cmake --build $build_dir
  [ $? -eq 0 ] && print_result "OK" || print_fatal "Building failed"
}


function build_install ()
{
  # make install
  print_check "Installing"

  chdir_command="cmake -E chdir $build_dir"
  if [ "$build_generator" = "ninja" ]; then
    $chdir_command ninja install
	else
    $chdir_command make install
  fi

  [ $? -eq 0 ] && print_result "OK" || print_fatal "Installation failed"
}


function build_package ()
{
  print_check "Preparing package directory"

  if [ ! -d "$build_dir" ]; then
    print_fatal "Build directory not found. please build first"
  fi

  print_check "Checking manager server directory"
  if [ ! -d "$source_dir/cubridmanager" -o ! -d "$source_dir/cubridmanager/server" ]; then
    without_cmserver="true"
    print_error "Manager server source path does not exist. It will not be packaged"
  fi

  print_check "Checking JDBC directory"
  if [ ! -d "$source_dir/cubrid-jdbc" -o ! -d "$source_dir/cubrid-jdbc/src" ]; then
    without_jdbc="true"
    print_error "JDBC source path does not exist. It will not be packaged"
  fi
  
  print_check "Checking CCI directory"
  if [ ! -d "$source_dir/cubrid-cci" -o ! -d "$source_dir/cubrid-cci/src" ]; then
    with_cci="false"
    print_error "CCI source path does not exist. It will not be packaged"
  else 
    with_cci="true"
  fi

  if [ ! -d $output_dir ]; then
    mkdir -p $output_dir
  fi
  
  print_result "OK"

  for package in $packages; do
    print_check "Packing package for $package"
    case $package in
      src|zip_src)
	src_package_name="$product_name_lower-$version"
	if [ "$package" = "src" ]; then
	  package_name="$src_package_name.tar.gz"
	  archive_cmd="tar czf $build_dir/$package_name -T -"
	else
	  package_name="$src_package_name.zip"
	  archive_cmd="zip -q $build_dir/$package_name -@"
	fi
	# add VERSION-DIST instead of VERSION file for full version string
  if [ -d $source_dir/.git -a -f $source_dir/VERSION ]; then
	  (cd $source_dir && echo "$version" > VERSION-DIST && ln -sfT . cubrid-$version &&
	    (git ls-files -o VERSION-DIST ; git ls-files &&
	      (cd $source_dir/cubridmanager && git ls-files) | sed -e "s|^|cubridmanager/|" &&
	      ([ "$without_jdbc" = "true" ] || (cd $source_dir/cubrid-jdbc  && git ls-files -o output/VERSION-DIST; git ls-files) | sed -e "/^VERSION$/d" | sed -e "s|^|cubrid-jdbc/|") &&
	      ([ "$with_cci" = "false" ] || (cd $source_dir/cubrid-cci  && git ls-files -o CCI-VERSION-DIST; git ls-files) | sed -e "/^BUILD_NUMBER$/d" | sed -e "s|^|cubrid-cci/|")) |
              sed -e "/^VERSION$/d" -e "/^cubrid-jdbc$/d" -e "/^cubrid-cci$/d" -e "s|^|cubrid-$version/|" | $archive_cmd &&
	      rm cubrid-$version VERSION-DIST)
  else
    #Only handles packaging process when build to packaging file.
    if [ "$package" = "src" ]; then
      echo "-- Packaging Source to tar.gz"
      (cd $source_dir && tar czf $build_dir/$package_name --exclude build_${build_target}_${build_mode} -C ${source_dir%/*} ${source_dir##*/})
    else
      echo "-- Packaging Source to ZIP"
      (cd ${source_dir%/*} && zip --symlinks -rq $build_dir/$package_name ${source_dir##*/} -x \*build_${build_target}_${build_mode}\* && cd $source_dir)
    fi
  fi

	if [ $? -eq 0 ]; then
	  output_packages="$output_packages $package_name"
	  [ $build_dir -ef $output_dir ] || mv -f $build_dir/$package_name $output_dir
	else
	  false
	fi
      ;;
      tarball|shell|cci|rpm)
	if [ ! -d "$prefix_dir" ]; then
	  print_fatal "Prefix directory not found"
	fi

	if [ "$package" = "cci" ]; then
	  if [ "$with_cci" = "true" ]; then
	    cci_version=$(cat $source_dir/cubrid-cci/CCI-VERSION-DIST)
            package_basename="$product_name-CCI-$cci_version-Linux.$build_target"
	  fi
  else
    # the version of the binaries, which the build wrote and CPack names the package after
    version_dist=$build_dir/VERSION-DIST
    [ $build_dir -ef $source_dir ] && version_dist=$build_dir/CMakeFiles/VERSION-DIST
    package_version=$version
    [ -f $version_dist ] && package_version=$(cat $version_dist)
    package_basename="$product_name-$package_version-Linux.$build_target"
  fi
  
	# The optdebug build masquerades as a debug package so CTP and other tooling
	# handle it exactly like debug. This must match CPACK_PACKAGE_FILE_SUFFIX
	# (-debug) set in CMakeLists.txt, otherwise the package summary below cannot
	# locate the file produced by cpack.
	package_mode="$build_mode"
	[ "$build_mode" = "optdebug" ] && package_mode="debug"
	if [ ! "$package_mode" = "release" ]; then
	  package_basename="$package_basename-$package_mode"
	fi
	if [ "$package" = "tarball" ]; then
	  package_name="$package_basename.tar.gz"
	  (cd $build_dir && cpack -G TGZ -B $output_dir)
	elif [ "$package" = "shell" ]; then
	  package_name="$package_basename.sh"
	  (cd $build_dir && cpack -G STGZ -B $output_dir)
	elif [ "$package" = "cci" ]; then
	  if [ "$with_cci" = "true" ]; then
	    package_name="$package_basename.tar.gz"
	    (cd $build_dir && cpack -G TGZ -D CPACK_COMPONENTS_ALL="CCI" -B $output_dir)
	  fi
	elif [ "$package" = "rpm" ]; then
	  package_name="$package_basename.rpm"
	  (cd $build_dir && cpack -G RPM -B $output_dir)
	fi
	if [ $? -eq 0 ]; then
	  output_packages="$output_packages $package_name"
	  # clean temp directory for pack
	  rm -rf $output_dir/_CPack_Packages
	else
	  false
	fi
      ;;
      jdbc)
        if [ "$without_jdbc" = "false" ]; then
          jar_files=$(ls $source_dir/cubrid-jdbc/cubrid-jdbc-*.jar)
          jdbc_version=$(cat $source_dir/cubrid-jdbc/output/VERSION-DIST)
          package_name="cubrid-jdbc-$jdbc_version"
          cp $source_dir/cubrid-jdbc/cubrid-jdbc-*.jar $output_dir
          [ $? -eq 0 ] && output_packages="$output_packages $jar_files"
        fi
      ;;
    esac
    [ $? -eq 0 ] && print_result "OK [$package_name]" || print_fatal "Packaging for $package failed"
  done
}


function build_post ()
{
  # post job
  echo "[`date +'%F %T'`] Completed"
  echo ""
  echo "*** Summary ***"
  echo "  Target [$build_args]"
  echo "  Version [$version]"
  echo "  Build mode [$build_target/$build_mode]"
  if [ -n "$configure_options" ]; then
    echo "    Configured with [$configure_options]"
  fi
  if [ -n "$output_packages" ]; then
    echo "  Generated packages in [$output_dir]"
    for pkg in $(echo $output_packages|tr " " "\n"|sort -u|tr "\n" " "); do
      echo "    -" $(cd $output_dir && md5sum $pkg)
    done
  fi
  echo ""
}


function show_usage ()
{
  echo "Usage: $0 [OPTIONS] [TARGET...]"
  echo " OPTIONS (must come before TARGET)"
  echo "  -t arg  Set target machine (64(x86_64) only; 32-bit builds are not supported); [default: 64]"
  echo "  -m arg  Set build mode(release, debug, optdebug, coverage or profile); [default: release]"
  echo "  -g arg  Specifies the generator for a build (make, ninja); [default: ninja]"
  echo "  -c opts Set configure options; [default: NONE]"
  echo "  -C arg  Specify compiler (gcc, clang or clang<N>; clang<N> or clang-<N> uses clang-<N>/clang++-<N>);"
  echo "          [default: none, uses the system default compiler or \$CC/\$CXX]"
  echo "  -s path Set source path; [default: current directory]"
  echo "  -b path Set build path; [default: <source path>/build_<target>_<mode>]"
  echo "  -p path Set prefix path; [default: <build_path>/_install/$product_name]"
  echo "  -o path Set package output path; [default: <build_path>]"
  if [ "x$JAVA_HOME" = "x" ]; then
    echo "  -j path Set JAVA_HOME path; [default: $default_java_dir]"
  else
    echo "  -j path Set JAVA_HOME path; [default: $JAVA_HOME]"
  fi
  echo "  -z arg  Packages to generate, comma or space separated"
  echo "          (src, zip_src, tarball, shell, cci, jdbc, rpm or all); [default: all]"
  echo "          all: src zip_src tarball shell cci jdbc rpm for release, tarball shell jdbc cci otherwise"
  echo "  -x arg  Enable or disable CCI_XA (distributed transaction/XA) support (on, off); [default: on]"
  echo "  -v      Print the version of the source tree and exit"
  echo "  -? | -h Show this help message and exit"
  echo ""
  echo " TARGET"
  echo "  all        clean build dist; clean build for coverage and profile (default)"
  echo "  clean      Remove the contents of the build path and the prefix path"
  echo "  build      configure compile install"
  echo "  dist       Create packages (-z); skipped for coverage"
  echo "  configure, compile, install"
  echo "             Run one step of build"
  echo ""
  echo " EXAMPLES"
  echo "  $0                         # Build and pack all packages (release)"
  echo "  $0 -m release build        # Release build only"
  echo "  $0 -m debug dist           # Create debug mode packages"
  echo "  $0 -m optdebug build       # Optimized-debug build (asserts on, release-level speed)"
  echo "  $0 -z tarball,shell dist   # Create the tarball and shell packages only"
  echo ""
}


function get_options ()
{
  while getopts ":t:m:g:s:b:p:o:j:c:C:z:x:vh" opt; do
    case $opt in
      t ) build_target="$OPTARG" ;;
      m ) build_mode="$OPTARG" ;;
      g ) build_generator="$OPTARG" ;;
      s ) source_dir="$OPTARG" ;;
      b ) build_dir="$OPTARG" ;;
      p ) prefix_dir="$OPTARG" ;;
      o ) output_dir="$OPTARG" ;;
      j ) java_dir="$OPTARG" ;;
      c )
	for optval in "$OPTARG"
	do
	  configure_options="$configure_options $optval"
	done
      ;;
      C ) compiler="$OPTARG" ;;
      z )
	# accept both comma and space separated package names
	if [ -z "${OPTARG//[,[:space:]]/}" ]; then
	  show_usage; print_fatal "Option -z requires a package name"
	fi
	packages="$packages ${OPTARG//,/ }"
      ;;
      x ) support_xa="$OPTARG" ;;
      v ) print_version_only=1 ;;
      h ) show_usage; exit 0 ;;
      : ) show_usage; print_fatal "Option -$OPTARG requires an argument" ;;
      \? )
	# getopts reports both '-?' and an unknown option as '?'; tell them apart by OPTARG
	if [ "$OPTARG" = "?" ]; then
	  show_usage
	  exit 0
	fi
	show_usage; print_fatal "Invalid option: -$OPTARG"
      ;;
    esac
  done
  shift $(($OPTIND - 1))

  source_dir=$(readlink -f $source_dir)
  if [ ! -d "$source_dir" ]; then
    print_fatal "Source path [$source_dir] does not exist"
  fi
  # check the source tree here too, so that a wrong -s fails before the build directory is created
  if [ ! -d "$source_dir/src" ]; then
    print_fatal "Source path [$source_dir] is not a CUBRID source tree (no src directory)"
  fi

  # -v needs only the source path; do not validate the other options or create any directory
  if [ $print_version_only -eq 1 ]; then
    return 0
  fi

  # validate every option and target before any directory is created or any target runs,
  # so that a typo does not fail only after the clean target has emptied the directories
  case $build_target in
    x86_64|x64|64|64bit) build_target="x86_64";;
    i386|x86|32|32bit) show_usage; print_fatal "Target machine [$build_target] is not supported; 32-bit builds are not supported since CUBRID 10.2" ;;
    *) show_usage; print_fatal "Target machine [$build_target] is not a valid target machine" ;;
  esac

  case $build_mode in
    release|debug|optdebug|coverage|profile);;
    *) show_usage; print_fatal "Mode [$build_mode] is not a valid mode" ;;
  esac

  case $build_generator in
    make|ninja);;
    *) show_usage; print_fatal "Generator [$build_generator] is not a valid generator" ;;
  esac

  if [ -n "$compiler" ]; then
    # clang-<N> is the name of the binary; take it as clang<N>
    case $compiler in
      clang-[0-9]*) compiler="clang${compiler#clang-}" ;;
    esac
    if [[ ! "$compiler" =~ ^(gcc|clang[0-9]*)$ ]]; then
      show_usage; print_fatal "Compiler [$compiler] is not a valid compiler"
    fi
  fi

  case ${support_xa,,} in
    on|true|yes) support_xa="true" ;;
    off|false|no) support_xa="false" ;;
    *) show_usage; print_fatal "Invalid value [$support_xa] for -x (use on or off)" ;;
  esac

  [ "x$packages" = "x" ] && packages=$default_packages
  for i in $packages; do
    case $i in
      src|zip_src|tarball|shell|cci|jdbc|rpm|all|ALL);;
      *) show_usage; print_fatal "Package [$i] is not a valid package" ;;
    esac
  done

  for i in "$@"; do
    case $i in
      all|ALL)
	if [ $# -gt 1 ]; then
	  show_usage; print_fatal "Build target [$i] cannot be combined with other targets"
	fi
      ;;
      clean|build|dist|configure|compile|install);;
      -*) show_usage; print_fatal "Build target [$i] is not valid; options must come before targets" ;;
      *) show_usage; print_fatal "Build target [$i] is not a valid target" ;;
    esac
  done

  if [ "x$build_dir" = "x" ]; then
    build_dir="$source_dir/build_${build_target}_${build_mode}"
  fi
  # convert paths to absolute path
  [ ! -d "$build_dir" ] && mkdir -p $build_dir
  build_dir=$(readlink -f $build_dir)

  if [ "x$prefix_dir" = "x" ]; then
    prefix_dir="$build_dir/_install/$product_name"
  else
    [ ! -d "$prefix_dir" ] && mkdir -p $prefix_dir
    prefix_dir=$(readlink -f $prefix_dir)
  fi

  for i in $packages; do
    if [ "$i" = "all" -o "$i" = "ALL" ]; then
      packages="all"
      break
    fi
  done
  if [ "$packages" = "all" -o "$packages" = "ALL" ]; then
    case $build_mode in
      release)
	packages="src zip_src tarball shell cci jdbc rpm"
	;;
      *)
	packages="tarball shell jdbc cci"
	;;
    esac
  fi

  if [ "x$output_dir" = "x" ]; then
    output_dir="$build_dir"
  fi
  [ ! -d "$output_dir" ] && mkdir -p $output_dir
  output_dir=$(readlink -f $output_dir)

  if [ $# -gt 0 ]; then
    build_args="$@"
    echo "[`date +'%F %T'`] Build target [$build_args]"
  fi
}


function build_dist ()
{
  if [ "$build_mode" = "coverage" ]; then
    print_error "Packages with coverage mode is not supported. Skip"
    return 0
  fi

  build_package
}


function build_build ()
{
  build_configure && build_compile && build_install
}



# main
{
  get_options "$@"
} &&
{
  build_initialize
} &&
{
  declare -f target

  if [ "$build_args" = "all" -o "$build_args" = "ALL" ]; then
    case $build_mode in
      release|debug|optdebug)
	build_args="clean build dist"
	;;
      *)
	build_args="clean build"
	;;
    esac
  fi

  for i in $build_args; do
    target=$i
    echo ""
    echo "[`date +'%F %T'`] Entering target [$target]"
    build_$target
    if [ $? -ne 0 ]; then
      echo ""
      print_fatal "*** [`date +'%F %T'`] Failed target [$target]"
    fi
    echo ""
    echo "[`date +'%F %T'`] Leaving target [$target]"
    echo ""
  done
} &&
{
  build_post
}

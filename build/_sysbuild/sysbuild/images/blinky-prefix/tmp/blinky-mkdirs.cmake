# Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
# file LICENSE.rst or https://cmake.org/licensing for details.

cmake_minimum_required(VERSION ${CMAKE_VERSION}) # this file comes with cmake

# If CMAKE_DISABLE_SOURCE_CHANGES is set to true and the source directory is an
# existing directory in our source tree, calling file(MAKE_DIRECTORY) on it
# would cause a fatal error, even though it would be a no-op.
if(NOT EXISTS "C:/ncs/v3.4.1/zephyr/samples/basic/blinky")
  file(MAKE_DIRECTORY "C:/ncs/v3.4.1/zephyr/samples/basic/blinky")
endif()
file(MAKE_DIRECTORY
  "C:/ncs/v3.4.1/zephyr/samples/basic/blinky/build/blinky"
  "C:/ncs/v3.4.1/zephyr/samples/basic/blinky/build/_sysbuild/sysbuild/images/blinky-prefix"
  "C:/ncs/v3.4.1/zephyr/samples/basic/blinky/build/_sysbuild/sysbuild/images/blinky-prefix/tmp"
  "C:/ncs/v3.4.1/zephyr/samples/basic/blinky/build/_sysbuild/sysbuild/images/blinky-prefix/src/blinky-stamp"
  "C:/ncs/v3.4.1/zephyr/samples/basic/blinky/build/_sysbuild/sysbuild/images/blinky-prefix/src"
  "C:/ncs/v3.4.1/zephyr/samples/basic/blinky/build/_sysbuild/sysbuild/images/blinky-prefix/src/blinky-stamp"
)

set(configSubDirs )
foreach(subDir IN LISTS configSubDirs)
    file(MAKE_DIRECTORY "C:/ncs/v3.4.1/zephyr/samples/basic/blinky/build/_sysbuild/sysbuild/images/blinky-prefix/src/blinky-stamp/${subDir}")
endforeach()
if(cfgdir)
  file(MAKE_DIRECTORY "C:/ncs/v3.4.1/zephyr/samples/basic/blinky/build/_sysbuild/sysbuild/images/blinky-prefix/src/blinky-stamp${cfgdir}") # cfgdir has leading slash
endif()

# SPDX-License-Identifier: GPL-3.0-or-later
# IC-7760 I/Q  --  SoapySDR support module
#
# Builds libSoapyIC7760IQ.so and installs it into the SoapySDR modules dir, so
# the rig enumerates as driver=ic7760iq in every Soapy-aware app. The C
# transport (ftdev/civ) is compiled straight into the module, so there is no
# separate library to install.
#
#   cd soapy && mkdir build && cd build && cmake .. && make && sudo make install
#   SoapySDRUtil --probe="driver=ic7760iq"

cmake_minimum_required(VERSION 3.10)
project(SoapyIC7760IQ CXX C)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE "Release")
endif()

find_package(SoapySDR CONFIG REQUIRED)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED libusb-1.0)

# Transport sources live one level up in ../src; compile them into the module.
set(TRANSPORT_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../src)

include_directories(${TRANSPORT_DIR} ${LIBUSB_INCLUDE_DIRS})

SOAPY_SDR_MODULE_UTIL(
	TARGET SoapyIC7760IQ
	SOURCES
		SoapyIC7760IQ.cpp
		ring_shim.c
		${TRANSPORT_DIR}/ftdev.c
		${TRANSPORT_DIR}/civ.c
	LIBRARIES
		${LIBUSB_LIBRARIES}
		pthread
)

cmake_minimum_required(VERSION 3.15)
project(evolution-blacklist-mail VERSION 1.0.0 LANGUAGES C)

if(NOT CMAKE_BUILD_TYPE)
	set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

find_package(PkgConfig REQUIRED)
# EUIManager/EUIAction, used for the menus, first appeared in Evolution 3.56.
pkg_check_modules(EVO REQUIRED IMPORTED_TARGET
	evolution-shell-3.0>=3.56 evolution-mail-3.0 libemail-engine camel-1.2)

option(SYSTEM_INSTALL "Install for all users (needs root) instead of the current user" OFF)

pkg_get_variable(EVO_PREFIX evolution-shell-3.0 prefix)
pkg_get_variable(EVO_PRIVLIBDIR evolution-shell-3.0 privlibdir)

if(SYSTEM_INSTALL)
	set(PLUGIN_DIR "${EVO_PRIVLIBDIR}/plugins")
else()
	# Cached, to not change when CMake re-runs with a different environment
	if(NOT "$ENV{XDG_DATA_HOME}" STREQUAL "")
		set(USER_DATA_DIR "$ENV{XDG_DATA_HOME}" CACHE PATH "User data directory to install to")
	else()
		set(USER_DATA_DIR "$ENV{HOME}/.local/share" CACHE PATH "User data directory to install to")
	endif()
	# Evolution looks below this directory for the system plugin path with its
	# prefix cut, like .../evolution/modules/lib64/evolution/plugins
	string(REGEX REPLACE "^${EVO_PREFIX}/" "" PLUGIN_SUBDIR "${EVO_PRIVLIBDIR}/plugins")
	set(PLUGIN_DIR "${USER_DATA_DIR}/evolution/modules/${PLUGIN_SUBDIR}")
endif()

set(PLUGIN_NAME org-gnome-blacklist-mail)
add_library(${PLUGIN_NAME} MODULE blacklist-mail.c)
target_link_libraries(${PLUGIN_NAME} PRIVATE PkgConfig::EVO)
target_compile_definitions(${PLUGIN_NAME} PRIVATE G_LOG_DOMAIN="blacklist-mail")
target_compile_options(${PLUGIN_NAME} PRIVATE -Wall -Wextra -Wno-unused-parameter)

set(PLUGIN_FILE "${PLUGIN_DIR}/lib${PLUGIN_NAME}${CMAKE_SHARED_MODULE_SUFFIX}")
configure_file(${PLUGIN_NAME}.eplug.in ${PLUGIN_NAME}.eplug @ONLY)

install(TARGETS ${PLUGIN_NAME} LIBRARY DESTINATION ${PLUGIN_DIR})
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${PLUGIN_NAME}.eplug DESTINATION ${PLUGIN_DIR})

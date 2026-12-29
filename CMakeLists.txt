CMAKE_MINIMUM_REQUIRED(VERSION 3.12)

PROJECT(quake3e C)

SET(CNAME "quake3e")
SET(DNAME "quake3e.ded")

SET(RENDERER_PREFIX ${CNAME})
SET(RENDERER_DEFAULT opengl CACHE STRING "opengl, vulkan, opengl2 or both (two static clients)")

OPTION(USE_SDL "" ON)
OPTION(USE_CURL "" ON)
OPTION(USE_LOCAL_HEADERS "" ON)
OPTION(USE_VULKAN "" ON)
OPTION(USE_SYSTEM_JPEG "" OFF)
OPTION(USE_RENDERER_DLOPEN "" ON)

# RENDERER_DEFAULT=both: build two static clients (quake3e-opengl and
# quake3e-vulkan) in a single pass, common objects are compiled once with
# both APIs enabled and linked separately with each renderer.
IF(RENDERER_DEFAULT STREQUAL "both")
	SET(DUAL_CLIENTS ON)
	SET(USE_RENDERER_DLOPEN OFF)
	SET(USE_VULKAN ON)
ENDIF()

SET(CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake_modules)

AUX_SOURCE_DIRECTORY(code/qcommon QCOMMON_SRCS)
# exclude platform-dependent QVM bytecode compilers
list(FILTER QCOMMON_SRCS EXCLUDE REGEX ".*vm_[alpx].*.c")
# add platform-dependent QVM bytecode compilers
IF(CMAKE_SYSTEM_PROCESSOR MATCHES AMD64|x86|i*86)
	IF(CMAKE_SYSTEM_PROCESSOR MATCHES AMD64)
		IF(WIN32)
			SET(BINEXT .x64)
		ELSE()
			SET(BINEXT .x86_64)
		ENDIF()
	ENDIF()
	IF(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
		SET(RENDEXT _x86_64)
	ELSE()
		SET(RENDEXT _x86)
	ENDIF()
	list(APPEND QCOMMON_SRCS code/qcommon/vm_x86.c)
ELSEIF(CMAKE_SYSTEM_PROCESSOR MATCHES aarch64|arm64)
	SET(BINEXT .aarch64)
	SET(RENDEXT _aarch64)
	list(APPEND QCOMMON_SRCS code/qcommon/vm_aarch64.c)
ELSEIF(CMAKE_SYSTEM_PROCESSOR MATCHES arm*)
	SET(BINEXT .arm)
	SET(RENDEXT _arm)
	list(APPEND QCOMMON_SRCS code/qcommon/vm_armv7l.c)
ELSEIF(CMAKE_SYSTEM_PROCESSOR MATCHES "ppc64le|ppc64")
	IF(CMAKE_SYSTEM_PROCESSOR MATCHES "ppc64le")
		SET(BINEXT .ppc64le)
		SET(RENDEXT _ppc64le)
		list(APPEND QCOMMON_SRCS code/qcommon/vm_powerpc.c)
	ELSE()
		SET(BINEXT .ppc64)
		SET(RENDEXT _ppc64)
		list(APPEND QCOMMON_SRCS code/qcommon/vm_powerpc.c)
	ENDIF()
	ADD_COMPILE_OPTIONS(-mcpu=power8 -mvsx)
ELSE()
	TARGET_COMPILE_DEFINITIONS(qcommon PRIVATE -DNO_VM_COMPILED)
	TARGET_COMPILE_DEFINITIONS(qcommon_ded PRIVATE -DNO_VM_COMPILED)
ENDIF()

# snd_mix_x86_64.s provides S_WriteLinearBlastStereo16_SSE_x64, referenced
# by snd_mix.c on x86_64 non-MSVC builds (was missing, client failed to link)
IF(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64" AND NOT MSVC)
	ENABLE_LANGUAGE(ASM)
	SET(CLIENT_ASM_SRCS code/asm/snd_mix_x86_64.s)
	# the .s file uses C preprocessor directives (see DO_AS in Makefile)
	SET_SOURCE_FILES_PROPERTIES(${CLIENT_ASM_SRCS} PROPERTIES COMPILE_OPTIONS "-x;assembler-with-cpp;-DELF")
ENDIF()

# botlib
AUX_SOURCE_DIRECTORY(code/botlib BOTLIB_SRCS)
ADD_LIBRARY(botlib OBJECT ${BOTLIB_SRCS})
TARGET_COMPILE_DEFINITIONS(botlib PRIVATE BOTLIB)

AUX_SOURCE_DIRECTORY(code/server SERVER_SRCS)
list(REMOVE_ITEM SERVER_SRCS code/server/sv_rankings.c)

# universal binary
ADD_LIBRARY(qcommon OBJECT ${QCOMMON_SRCS} ${SERVER_SRCS})

# dedicated server
ADD_LIBRARY(qcommon_ded OBJECT ${QCOMMON_SRCS} ${SERVER_SRCS})
TARGET_COMPILE_DEFINITIONS(qcommon_ded PUBLIC DEDICATED)

IF(NO_VM_COMPILED)
	TARGET_COMPILE_DEFINITIONS(qcommon PRIVATE NO_VM_COMPILED)
	TARGET_COMPILE_DEFINITIONS(qcommon_ded PRIVATE NO_VM_COMPILED)
ENDIF()

# client + cURL
AUX_SOURCE_DIRECTORY(code/client CLIENT_SRCS)
IF(NOT USE_CURL)
	list(REMOVE_ITEM CLIENT_SRCS code/client/cl_curl.c)
ENDIF()

#ADD_LIBRARY(client OBJECT ${CLIENT_SRCS})

# jpeg
IF(USE_SYSTEM_JPEG)
	ADD_LIBRARY(client OBJECT ${CLIENT_SRCS} ${CLIENT_ASM_SRCS})
	find_package(JPEG REQUIRED)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE -DUSE_SYSTEM_JPEG)
	TARGET_LINK_LIBRARIES(client ${JPEG_LIBRARIES})
ELSE()
	AUX_SOURCE_DIRECTORY(code/libjpeg JPEG_SRCS)
	#ADD_LIBRARY(jpeg ${JPEG_SRCS})
	#TARGET_LINK_LIBRARIES(client jpeg)
	ADD_LIBRARY(client OBJECT ${CLIENT_SRCS} ${CLIENT_ASM_SRCS} ${JPEG_SRCS})
ENDIF()

# Windows: link the bundled static libcurl and compile the vendored zlib
# (code/libz) into the client. Never link the toolchain zlib dynamically:
# without a static libz.a the exe would import zlib1.dll, which is not
# shipped, and fail to start on a clean Windows. The MSVC libcurl_a.lib
# was built without zlib, so the extra zlib objects are simply unused there.
IF(WIN32 AND USE_CURL)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE CURL_STATICLIB)
	TARGET_SOURCES(client PRIVATE
		code/libz/adler32.c
		code/libz/compress.c
		code/libz/crc32.c
		code/libz/deflate.c
		code/libz/infback.c
		code/libz/inffast.c
		code/libz/inflate.c
		code/libz/inftrees.c
		code/libz/trees.c
		code/libz/uncompr.c
		code/libz/zutil.c)
	TARGET_INCLUDE_DIRECTORIES(client PRIVATE code/libcurl/windows/include)
	IF(MSVC)
		IF(CMAKE_SIZEOF_VOID_P EQUAL 8)
			TARGET_LINK_LIBRARIES(client ${CMAKE_CURRENT_SOURCE_DIR}/code/libcurl/windows/vs2017/lib64/libcurl_a.lib crypt32)
		ELSE()
			TARGET_LINK_LIBRARIES(client ${CMAKE_CURRENT_SOURCE_DIR}/code/libcurl/windows/vs2017/lib32/libcurl_a.lib crypt32)
		ENDIF()
	ELSE()
		IF(CMAKE_SIZEOF_VOID_P EQUAL 8)
			TARGET_LINK_LIBRARIES(client ${CMAKE_CURRENT_SOURCE_DIR}/code/libcurl/windows/mingw/lib64/libcurl.a crypt32)
		ELSE()
			TARGET_LINK_LIBRARIES(client ${CMAKE_CURRENT_SOURCE_DIR}/code/libcurl/windows/mingw/lib32/libcurl.a crypt32)
		ENDIF()
	ENDIF()
ENDIF()

# renderers
AUX_SOURCE_DIRECTORY(code/renderercommon RENDERER_COMMON_SRCS)
AUX_SOURCE_DIRECTORY(code/renderer RENDERER_GL_SRCS)
AUX_SOURCE_DIRECTORY(code/renderervk RENDERER_VK_SRCS)

IF(USE_RENDERER_DLOPEN)
	SET(AUX_SRCS
		code/qcommon/q_shared.c
		code/qcommon/puff.c
		code/qcommon/q_math.c
	)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE USE_RENDERER_DLOPEN RENDERER_PREFIX="${RENDERER_PREFIX}" RENDERER_DEFAULT=${RENDERER_DEFAULT})

	ADD_LIBRARY(${RENDERER_PREFIX}_opengl${RENDEXT} SHARED ${RENDERER_GL_SRCS} ${RENDERER_COMMON_SRCS} ${AUX_SRCS})
	TARGET_COMPILE_DEFINITIONS(${RENDERER_PREFIX}_opengl${RENDEXT} PRIVATE USE_RENDERER_DLOPEN)
	SET_TARGET_PROPERTIES(${RENDERER_PREFIX}_opengl${RENDEXT} PROPERTIES PREFIX "")

	ADD_LIBRARY(${RENDERER_PREFIX}_vulkan${RENDEXT} SHARED ${RENDERER_VK_SRCS} ${RENDERER_COMMON_SRCS} ${AUX_SRCS})
	TARGET_COMPILE_DEFINITIONS(${RENDERER_PREFIX}_vulkan${RENDEXT} PRIVATE USE_RENDERER_DLOPEN)
	SET_TARGET_PROPERTIES(${RENDERER_PREFIX}_vulkan${RENDEXT} PROPERTIES PREFIX "")

	IF(UNIX)
		TARGET_LINK_LIBRARIES(${RENDERER_PREFIX}_opengl${RENDEXT} PRIVATE m)
		TARGET_LINK_LIBRARIES(${RENDERER_PREFIX}_vulkan${RENDEXT} PRIVATE m)
	ENDIF()
ELSEIF(DUAL_CLIENTS)
	ADD_LIBRARY(${RENDERER_PREFIX}_opengl OBJECT ${RENDERER_GL_SRCS} ${RENDERER_COMMON_SRCS})
	ADD_LIBRARY(${RENDERER_PREFIX}_vulkan OBJECT ${RENDERER_VK_SRCS} ${RENDERER_COMMON_SRCS})
ELSE()
	IF(USE_VULKAN)
		ADD_LIBRARY(${RENDERER_PREFIX}_vulkan OBJECT ${RENDERER_VK_SRCS} ${RENDERER_COMMON_SRCS})
	ELSE()
		ADD_LIBRARY(${RENDERER_PREFIX}_opengl OBJECT ${RENDERER_GL_SRCS} ${RENDERER_COMMON_SRCS})
	ENDIF()
ENDIF()

# common function, window system
IF(UNIX)
	SET (Q3_SRCS
		code/unix/unix_main.c
		code/unix/unix_shared.c
		code/unix/linux_signals.c)

	IF(USE_SDL)
		AUX_SOURCE_DIRECTORY(code/sdl Q3_UI_SRCS)
	ELSE()
		SET(Q3_UI_SRCS
			code/unix/linux_glimp.c
			code/unix/linux_qgl.c
			code/unix/linux_snd.c
			code/unix/x11_dga.c
			code/unix/x11_randr.c
			code/unix/x11_vidmode.c)
		IF(USE_VULKAN)
			list(APPEND Q3_UI_SRCS code/unix/linux_qvk.c)
		ENDIF()
	ENDIF()

	IF(APPLE)
		SET(EXE_TYPE MACOSX_BUNDLE)
		list(APPEND Q3_SRCS code/unix/quake3_flat.icns)
		set_source_files_properties(code/unix/quake3_flat.icns PROPERTIES
			MACOSX_PACKAGE_LOCATION Resources)
		SET(MACOSX_BUNDLE_ICON_FILE quake3_flat.icns)
	ENDIF()
ELSEIF(WIN32)
	SET(EXE_TYPE WIN32)
	IF(MSVC)
		SET(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /MANIFEST:NO")
		ADD_COMPILE_DEFINITIONS(_CRT_SECURE_NO_WARNINGS) # v3.12+
	ENDIF()

	SET(Q3_SRCS
		code/win32/win_main.c
		code/win32/win_shared.c
		code/win32/win_syscon.c
		code/win32/win_resource.rc)

	SET(Q3_UI_SRCS
		code/win32/win_gamma.c
		code/win32/win_glimp.c
		code/win32/win_input.c
		code/win32/win_minimize.c
		code/win32/win_qgl.c
		code/win32/win_snd.c
		code/win32/win_wndproc.c)
	IF(USE_VULKAN)
		list(APPEND Q3_UI_SRCS code/win32/win_qvk.c)
	ENDIF()
ENDIF(UNIX)

ADD_LIBRARY(q3ui OBJECT ${Q3_UI_SRCS})

IF(NOT MSVC)
	IF(USE_SDL)
		find_package(SDL2 REQUIRED)
		TARGET_LINK_LIBRARIES(q3ui SDL2::Main)
	ELSEIF(UNIX)
		find_package (X11 REQUIRED)
		TARGET_LINK_LIBRARIES(q3ui ${X11_LIBRARIES})
	ENDIF()
ENDIF()

IF(USE_VULKAN)
	TARGET_COMPILE_DEFINITIONS(q3ui PRIVATE USE_VULKAN_API)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE USE_VULKAN_API)
ENDIF()

IF(USE_RENDERER_DLOPEN OR DUAL_CLIENTS OR NOT USE_VULKAN)
	TARGET_COMPILE_DEFINITIONS(q3ui PRIVATE USE_OPENGL_API)
	TARGET_COMPILE_DEFINITIONS(client PRIVATE USE_OPENGL_API)
ENDIF()

# client executable(s)

IF(DUAL_CLIENTS)
	ADD_EXECUTABLE(${CNAME}-opengl${BINEXT} ${EXE_TYPE} ${Q3_SRCS})
	TARGET_LINK_LIBRARIES(${CNAME}-opengl${BINEXT} qcommon botlib client q3ui ${RENDERER_PREFIX}_opengl)

	ADD_EXECUTABLE(${CNAME}-vulkan${BINEXT} ${EXE_TYPE} ${Q3_SRCS})
	TARGET_LINK_LIBRARIES(${CNAME}-vulkan${BINEXT} qcommon botlib client q3ui ${RENDERER_PREFIX}_vulkan)
ELSE()
	ADD_EXECUTABLE(${CNAME}${BINEXT} ${EXE_TYPE} ${Q3_SRCS})
	TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} qcommon botlib client q3ui)
	#TARGET_LINK_OPTIONS(${CNAME} PRIVATE -fno-pie) # v3.13+

	IF(NOT USE_RENDERER_DLOPEN)
		IF(USE_VULKAN)
			TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} ${RENDERER_PREFIX}_vulkan)
		ELSE()
			TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} ${RENDERER_PREFIX}_opengl)
		ENDIF()
	ENDIF()
ENDIF()

# dedicated server executable

ADD_EXECUTABLE(${DNAME}${BINEXT} ${EXE_TYPE} ${Q3_SRCS})
TARGET_LINK_LIBRARIES(${DNAME}${BINEXT} qcommon_ded botlib)
#TARGET_LINK_OPTIONS(${DNAME} PRIVATE -fno-pie) # v3.13+

IF(WIN32)
	# win_resource.rc references code/win32/qe3.ico and code/win32/q3.manifest
	# relative to the source root (Makefile builds there); make windres find
	# them when compiling from the CMake build directory.
	SET(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS} -I${CMAKE_CURRENT_SOURCE_DIR}")
	IF(DUAL_CLIENTS)
		TARGET_LINK_LIBRARIES(${CNAME}-opengl${BINEXT} winmm comctl32 ws2_32 iphlpapi)
		TARGET_LINK_LIBRARIES(${CNAME}-vulkan${BINEXT} winmm comctl32 ws2_32 iphlpapi)
	ELSE()
		TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} winmm comctl32 ws2_32 iphlpapi)
	ENDIF()
	TARGET_LINK_LIBRARIES(${DNAME}${BINEXT} winmm comctl32 ws2_32 iphlpapi)
ELSE()
	IF(DUAL_CLIENTS)
		TARGET_LINK_LIBRARIES(${CNAME}-opengl${BINEXT} m ${CMAKE_DL_LIBS})
		TARGET_LINK_LIBRARIES(${CNAME}-vulkan${BINEXT} m ${CMAKE_DL_LIBS})
	ELSE()
		TARGET_LINK_LIBRARIES(${CNAME}${BINEXT} m ${CMAKE_DL_LIBS})
	ENDIF()
	TARGET_LINK_LIBRARIES(${DNAME}${BINEXT} m ${CMAKE_DL_LIBS})
ENDIF()

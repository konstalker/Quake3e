#!/bin/bash
# Собирает quake3e (OpenGL + Vulkan, x86_64) под Linux и Windows (MinGW cross)
# и пакует результат в два архива:
#
#   build/quake3e-linux.zip    -> quake3e-linux/quake3e-opengl.x64
#                                 quake3e-linux/quake3e-vulkan.x64
#   build/quake3e-windows.zip  -> quake3e-windows/quake3e-opengl.x64.exe
#                                 quake3e-windows/quake3e-vulkan.x64.exe
#                                 quake3e-windows/zlib1.dll (страховка, см. package_windows)
#
# Промежуточные артефакты сборки лежат в build/archive-build/
# (release-linux-x86_64 / release-mingw64-x86_64), готовые бинарники
# дополнительно копируются в build/quake3e-linux/ и build/quake3e-windows/.
#
# Использование:
#   ./make-archives.sh                собрать обе платформы и упаковать
#   ./make-archives.sh --linux-only   только Linux
#   ./make-archives.sh --windows-only только Windows
#   ./make-archives.sh --no-build     не собирать, только упаковать уже собранное
#   ./make-archives.sh --clean        перед сборкой удалить release-каталоги
#   ./make-archives.sh -j 8           параллельность сборки (по умолчанию nproc)
#
# Зависимости:
#   Linux:   gcc, make, SDL2 (libsdl2-dev / sdl2), zip или 7z
#   Windows: x86_64-w64-mingw32-gcc + windres (кросс-компилятор MinGW-w64)
#            Arch:    sudo pacman -S mingw-w64-gcc mingw-w64-binutils
#            Debian:  sudo apt install gcc-mingw-w64-x86-64 binutils-mingw-w64-x86-64

set -euo pipefail

cd "$(dirname "$0")"

BUILD_DIR="build/archive-build"
OUT_DIR="build"
ARCH="x86_64"
JOBS="$(nproc 2>/dev/null || echo 4)"

DO_LINUX=1
DO_WINDOWS=1
DO_BUILD=1
DO_CLEAN=0

usage() {
	sed -n '2,27p' "$0" | sed 's/^# \{0,1\}//'
}

while [ $# -gt 0 ]; do
	case "$1" in
	--linux-only)   DO_WINDOWS=0 ;;
	--windows-only) DO_LINUX=0 ;;
	--no-build)     DO_BUILD=0 ;;
	--clean)        DO_CLEAN=1 ;;
	-j)
		shift
		[ $# -gt 0 ] || { echo "Ошибка: -j требует аргумент" >&2; exit 1; }
		JOBS="$1"
		;;
	-j*) JOBS="${1#-j}" ;;
	-h|--help) usage; exit 0 ;;
	*) echo "Неизвестный аргумент: $1" >&2; usage >&2; exit 1 ;;
	esac
	shift
done

die() {
	echo "Ошибка: $*" >&2
	exit 1
}

need_cmd() {
	command -v "$1" >/dev/null 2>&1 || die "не найдена команда '$1'. $2"
}

# zip или 7z для упаковки
if command -v zip >/dev/null 2>&1; then
	ZIP_CMD="zip"
elif command -v 7z >/dev/null 2>&1; then
	ZIP_CMD="7z"
else
	die "нужен zip или 7z для создания архивов (Arch: sudo pacman -S zip p7zip, Debian: sudo apt install zip p7zip-full)"
fi

LINUX_BIN_DIR="$BUILD_DIR/release-linux-$ARCH"
WINDOWS_BIN_DIR="$BUILD_DIR/release-mingw64-$ARCH"
LINUX_STAGE="$OUT_DIR/quake3e-linux"
WINDOWS_STAGE="$OUT_DIR/quake3e-windows"

build_linux() {
	need_cmd gcc "Установите gcc и SDL2 (Arch: sudo pacman -S gcc sdl2, Debian: sudo apt install gcc libsdl2-dev)."
	need_cmd make "Установите make."
	if [ "$DO_CLEAN" = 1 ]; then
		rm -rf "$LINUX_BIN_DIR"
	fi
	echo "==> Сборка Linux (dual: OpenGL + Vulkan, ARCH=$ARCH, -j$JOBS)"
	# то же самое, что `make dual`, но с явными BUILD_DIR/ARCH
	make -j"$JOBS" release \
		BUILD_DIR="$BUILD_DIR" ARCH="$ARCH" \
		USE_RENDERER_DLOPEN=0 RENDERER_DEFAULT=both
}

build_windows() {
	if ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
		die "не найден кросс-компилятор x86_64-w64-mingw32-gcc.
    Arch:    sudo pacman -S mingw-w64-gcc mingw-w64-binutils
    Debian:  sudo apt install gcc-mingw-w64-x86-64 binutils-mingw-w64-x86-64"
	fi
	need_cmd x86_64-w64-mingw32-windres "Установите binutils для MinGW-w64 (см. подсказку выше)."
	need_cmd make "Установите make."
	if [ "$DO_CLEAN" = 1 ]; then
		rm -rf "$WINDOWS_BIN_DIR"
	fi
	echo "==> Сборка Windows (MinGW cross, dual: OpenGL + Vulkan, ARCH=$ARCH, -j$JOBS)"
	# PLATFORM=mingw64 на Linux включает CROSS_COMPILING=1, Makefile сам
	# находит x86_64-w64-mingw32-gcc/windres/strip.
	# USE_SDL=0: нативный Win32-бэкенд, exe не требуют SDL264.dll.
	# USE_CURL=1 USE_CURL_DLOPEN=0 USE_BUNDLED_ZLIB=1: bundled static libcurl
	# + vendored zlib из code/libz компилируется в клиент по умолчанию,
	# поэтому exe не импортирует zlib1.dll ни на каком тулчейне (явно
	# передаём флаги, чтобы их не мог перебить Makefile.local).
	make -j"$JOBS" release \
		BUILD_DIR="$BUILD_DIR" PLATFORM=mingw64 ARCH="$ARCH" \
		USE_SDL=0 USE_RENDERER_DLOPEN=0 RENDERER_DEFAULT=both \
		USE_CURL=1 USE_CURL_DLOPEN=0 USE_BUNDLED_ZLIB=1
}

# copy_bin <src> <dst> <strip-cmd>
copy_bin() {
	[ -f "$1" ] || die "нет собранного бинарника: $1 (соберите проект или уберите --no-build)"
	cp "$1" "$2"
	chmod 0755 "$2"
	# strip только копию в архиве, артефакты в BUILD_DIR не трогаем
	if [ -n "${3:-}" ] && command -v "$3" >/dev/null 2>&1; then
		"$3" "$2" 2>/dev/null || echo "Предупреждение: не удалось strip $2" >&2
	fi
}

make_zip() {
	# make_zip <stage-dir> <zip-file> — архив содержит папку stage-dir целиком
	local stage="$1" zipfile="$2"
	rm -f "$zipfile"
	echo "==> Упаковка $zipfile"
	if [ "$ZIP_CMD" = "zip" ]; then
		(cd "$OUT_DIR" && zip -r -q "$(basename "$zipfile")" "$(basename "$stage")")
	else
		(cd "$OUT_DIR" && 7z a -tzip -bso0 -bsp0 "$(basename "$zipfile")" "$(basename "$stage")" >/dev/null)
	fi
}

package_linux() {
	echo "==> Подготовка $LINUX_STAGE"
	rm -rf "$LINUX_STAGE"
	mkdir -p "$LINUX_STAGE"
	copy_bin "$LINUX_BIN_DIR/quake3e-opengl.x64" "$LINUX_STAGE/quake3e-opengl.x64" strip
	copy_bin "$LINUX_BIN_DIR/quake3e-vulkan.x64" "$LINUX_STAGE/quake3e-vulkan.x64" strip
	make_zip "$LINUX_STAGE" "$OUT_DIR/quake3e-linux.zip"
}

# Проверяет импорты DLL у Windows-бинарников: exe должен зависеть только от
# системных DLL Windows. Чужая DLL (например zlib1.dll от динамического -lz)
# на чистой Windows без MSYS2 даёт ошибку загрузчика ещё до запуска игры.
check_windows_dlls() {
	local objdump_cmd=""
	if command -v x86_64-w64-mingw32-objdump >/dev/null 2>&1; then
		objdump_cmd="x86_64-w64-mingw32-objdump"
	elif command -v objdump >/dev/null 2>&1; then
		objdump_cmd="objdump"
	else
		echo "Предупреждение: не найден objdump, пропускаю проверку DLL-импортов" >&2
		return 0
	fi
	# Системные DLL Windows (+ UCRT api-ms-win-*), которые можно не поставлять.
	local system_dlls=" advapi32.dll bcrypt.dll comctl32.dll crypt32.dll gdi32.dll iphlpapi.dll kernel32.dll msvcrt.dll ntdll.dll ole32.dll sechost.dll shell32.dll ucrtbase.dll user32.dll winmm.dll ws2_32.dll wsock32.dll "
	local exe dll lower bad=""
	for exe in "$@"; do
		for dll in $("$objdump_cmd" -p "$exe" 2>/dev/null | awk '/DLL Name:/ {print $3}'); do
			lower="$(printf '%s' "$dll" | tr '[:upper:]' '[:lower:]')"
			case "$lower" in
			api-ms-win-*|ext-ms-win-*) continue ;;
			esac
			case "$system_dlls" in
			*" $lower "*) ;;
			*) bad="$bad $dll ($(basename "$exe"))" ;;
			esac
		done
	done
	if [ -n "$bad" ]; then
		die "Windows-бинарники импортируют несистемные DLL:$bad
    Положите DLL рядом с exe или залинкуйте библиотеку статически
    (для zlib: исходники в code/libz уже компилируются в клиент, см. Makefile)."
	fi
	echo "==> Проверка DLL-импортов: только системные DLL Windows"
}

# Ищет zlib1.dll в MinGW-тулчейне: сначала путь от самого компилятора,
# затем mingw64/bin рядом с gcc (MSYS2), затем ../x86_64-w64-mingw32/bin
# относительно /usr/bin (Arch/Debian). Печатает путь или возвращает 1.
find_zlib_dll() {
	local gcc_bin dll_dir candidate
	gcc_bin="$(command -v x86_64-w64-mingw32-gcc || true)"
	candidate="$(x86_64-w64-mingw32-gcc -print-file-name=zlib1.dll 2>/dev/null || true)"
	if [ -n "$candidate" ] && [ -f "$candidate" ]; then
		printf '%s\n' "$candidate"
		return 0
	fi
	if [ -n "$gcc_bin" ]; then
		dll_dir="$(dirname "$gcc_bin")"
		if [ -f "$dll_dir/zlib1.dll" ]; then
			printf '%s\n' "$dll_dir/zlib1.dll"
			return 0
		fi
		if [ -f "$dll_dir/../x86_64-w64-mingw32/bin/zlib1.dll" ]; then
			printf '%s\n' "$dll_dir/../x86_64-w64-mingw32/bin/zlib1.dll"
			return 0
		fi
	fi
	return 1
}

package_windows() {
	echo "==> Подготовка $WINDOWS_STAGE"
	rm -rf "$WINDOWS_STAGE"
	mkdir -p "$WINDOWS_STAGE"
	copy_bin "$WINDOWS_BIN_DIR/quake3e-opengl.x64.exe" "$WINDOWS_STAGE/quake3e-opengl.x64.exe" x86_64-w64-mingw32-strip
	copy_bin "$WINDOWS_BIN_DIR/quake3e-vulkan.x64.exe" "$WINDOWS_STAGE/quake3e-vulkan.x64.exe" x86_64-w64-mingw32-strip
	# Страховка по умолчанию: кладём zlib1.dll рядом с exe. Сами exe её
	# больше не импортируют (bundled zlib из code/libz залинкован статически,
	# см. USE_BUNDLED_ZLIB в Makefile), но DLL в архиве не помешает, если
	# пользователь положит рядом другой бинарь. Не нашлась в тулчейне -
	# не падаем: exe самодостаточен.
	local zlib_dll=""
	if zlib_dll="$(find_zlib_dll)"; then
		cp "$zlib_dll" "$WINDOWS_STAGE/zlib1.dll"
		chmod 0644 "$WINDOWS_STAGE/zlib1.dll"
		echo "==> zlib1.dll добавлена в архив (страховка): $zlib_dll"
	else
		echo "Предупреждение: zlib1.dll не найдена в MinGW-тулчейне, пропускаю (exe залинкован статически и не требует её)" >&2
	fi
	check_windows_dlls "$WINDOWS_STAGE/quake3e-opengl.x64.exe" "$WINDOWS_STAGE/quake3e-vulkan.x64.exe"
	make_zip "$WINDOWS_STAGE" "$OUT_DIR/quake3e-windows.zip"
}

if [ "$DO_LINUX" = 1 ]; then
	[ "$DO_BUILD" = 1 ] && build_linux
	package_linux
fi

if [ "$DO_WINDOWS" = 1 ]; then
	[ "$DO_BUILD" = 1 ] && build_windows
	package_windows
fi

echo ""
echo "Готово:"
[ "$DO_LINUX" = 1 ] && ls -lh "$OUT_DIR/quake3e-linux.zip"
[ "$DO_WINDOWS" = 1 ] && ls -lh "$OUT_DIR/quake3e-windows.zip"
echo ""
echo "Содержимое архивов:"
if command -v unzip >/dev/null 2>&1; then
	[ "$DO_LINUX" = 1 ] && { echo "--- quake3e-linux.zip"; unzip -l "$OUT_DIR/quake3e-linux.zip"; }
	[ "$DO_WINDOWS" = 1 ] && { echo "--- quake3e-windows.zip"; unzip -l "$OUT_DIR/quake3e-windows.zip"; }
elif [ "$ZIP_CMD" = "7z" ]; then
	[ "$DO_LINUX" = 1 ] && { echo "--- quake3e-linux.zip"; 7z l "$OUT_DIR/quake3e-linux.zip" | tail -n +18; }
	[ "$DO_WINDOWS" = 1 ] && { echo "--- quake3e-windows.zip"; 7z l "$OUT_DIR/quake3e-windows.zip" | tail -n +18; }
fi

exit 0

set(RPCEMU_CORE_SOURCES
    accelerators.c
    app_settings.c
    guest_subnet.c
    machine_lock.c
    net_slot.c
    superio.c
    parallel.c
    serial.c
    printer.c
    print_convert.c
    peripheral_config.c
    cdrom-iso.c
    cmos.c
    cp15.c
    edid.c
    display_mode.c
    support_files.c
    support_install.c
    gfxcard.c
    fdc.c
    fpa.c
    hostfs.c
    hostfs-unix.c
    hostcmd.c
    hostclipboard.c
    debugcmd.c
    debugexpr.c
    debugsym.c
    ide.c
    iomd.c
    keyboard.c
    openbus.c
    openbus_stub.c
    copro/copro_bus.c
    copro/openbus_coproc.c
    copro/cpu_rv32i.c
    copro/cpu_6502.c
    copro/cpu_6800.c
    copro/cpu_68000.c
    copro/cpu_68000_ea.c
    copro/cpu_68000_exc.c
    copro/cpu_68000_ops.c
    copro/cpu_6809.c
    copro/cpu_z80.c
    folder_move.c
    hostfs_advice.c
    hostfs_path.c
    hostfs_filetype.c
    mem.c
    perfprof.c
    rom_patch.c
    romload.c
    rpcemu.c
    savestate.c
    sound.c
    md5.c
    serial_host.c
    unzip.c
    vidc20.c
    podules.c
    podule_config.c
    podules/aka05.c
    podules/midimax.c
    podules/aka16.c
    podules/aka12.c
    podules/lark.c
    podules/etherh.c
    podules/common/n16550.c
    podules/common/scc2691.c
    podules/common/6522.c
    podules/ad1848.c
    podules/am7202a.c
    podules/common/sound_out_sdl2.c
    podulerom.c
    usb_ohci.c
    usbcard.c
    usb_host.c
    icside.c
    rpc.c
    rpc-machdep.c
    arm_common.c
    arm_disasm.c
    i8042.c
    disc.c
    disc_adf.c
    disc_hfe.c
    disc_mfm_common.c
    net_dissect.c
    netcapcmd.c
    netcapture.c
    network.c
    net_json.c
    net_switch.c
    network-nat.c
    broadcast_relay.c
    slirp/bootp.c
    slirp/cksum.c
    slirp/cutils.c
    slirp/if.c
    slirp/ip_icmp.c
    slirp/ip_input.c
    slirp/ip_output.c
    slirp/mbuf.c
    slirp/misc.c
    slirp/sbuf.c
    slirp/slirp.c
    slirp/socket.c
    slirp/tcp_input.c
    slirp/tcp_output.c
    slirp/tcp_subr.c
    slirp/tcp_timer.c
    slirp/udp.c
)

if(RPCEMU_DYNAREC)
    list(APPEND RPCEMU_CORE_SOURCES arm_dynarec.c)
    if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
        list(APPEND RPCEMU_CORE_SOURCES codegen_amd64.c)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "i386|i686|X86")
        list(APPEND RPCEMU_CORE_SOURCES codegen_x86.c)
    elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "aarch64|arm64|ARM64")
        list(APPEND RPCEMU_CORE_SOURCES codegen_arm64.c)
    else()
        message(FATAL_ERROR "No dynarec backend for processor ${CMAKE_SYSTEM_PROCESSOR}")
    endif()
else()
    list(APPEND RPCEMU_CORE_SOURCES arm.c codegen_null.c)
endif()

# Host-platform backends. Networking is NAT on every platform and needs nothing
# from the host, so there is no platform layer for it any more. The CD-ROM ioctl
# backend (cdrom-ioctl.c) is still Linux-only; elsewhere the portable ISO-file
# backend (cdrom-iso.c, listed above) is the only one.
if(NOT WIN32 AND NOT APPLE)
    list(APPEND RPCEMU_CORE_SOURCES cdrom-ioctl.c)
endif()

# The guest-side payload, embedded in the binary.
#
# These are the files an expansion card loads - the podule modules, the network
# and graphics card drivers, the podule ROMs, the template CMOS - and they are
# versioned with the emulator. Shipping them only as directories beside the
# program is what lets somebody run a new emulator against old copies: on
# Windows and Linux the release is one folder holding both the program and the
# user's data, so a person who keeps their folder and drops the new executable
# into it never receives the new modules at all. There is then nothing on that
# machine to repair them from.
#
# Embedding removes the failure rather than compensating for it. The modules
# cannot be out of step with the emulator because they are part of it, and
# extracting them into the data directory needs no network and no permission.
# It costs about 600KB in the binary.
#
# Generated at configure time, as the toolbar icons above are. The build is told
# to depend on each file it reads, so that editing a module and building again
# re-embeds it rather than silently keeping the copy from the last configure:
# the whole point of this is that the emulator and its guest modules cannot be
# out of step, and a stale embedded copy would put them back out of step in the
# one place hardest to notice. The directories are still staged into a release,
# for anyone who wants them on disc.
set(RPCEMU_PAYLOAD_DIRS poduleroms netroms gfxroms usbroms podules default)
set(_payload_c "${CMAKE_CURRENT_BINARY_DIR}/support_payload.c")
set(_payload_blobs "")
set(_payload_table "")
set(_payload_count 0)
foreach(_dir ${RPCEMU_PAYLOAD_DIRS})
    # CONFIGURE_DEPENDS so that a file appearing in or vanishing from one of these
    # directories re-runs cmake by itself.
    file(GLOB_RECURSE _found RELATIVE "${CMAKE_SOURCE_DIR}" CONFIGURE_DEPENDS
         "${CMAKE_SOURCE_DIR}/${_dir}/*")
    list(SORT _found)   # so two builds of the same tree produce the same file
    foreach(_rel ${_found})
        if(NOT IS_DIRECTORY "${CMAKE_SOURCE_DIR}/${_rel}")
            # ...and a dependency on the file itself, so that changing one
            # re-runs cmake too. The glob only notices the list changing.
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                         "${CMAKE_SOURCE_DIR}/${_rel}")
            string(MAKE_C_IDENTIFIER "${_rel}" _sym)
            file(READ "${CMAKE_SOURCE_DIR}/${_rel}" _hex HEX)
            file(MD5 "${CMAKE_SOURCE_DIR}/${_rel}" _md5)
            string(LENGTH "${_hex}" _hexlen)
            math(EXPR _size "${_hexlen} / 2")
            string(REGEX REPLACE "(..)" "0x\\1," _bytes "${_hex}")
            string(APPEND _payload_blobs
                   "static const unsigned char blob_${_sym}[] = { ${_bytes} };\n")
            string(APPEND _payload_table
                   "\t{ \"${_rel}\", \"${_md5}\", blob_${_sym}, ${_size} },\n")
            math(EXPR _payload_count "${_payload_count} + 1")
        endif()
    endforeach()
endforeach()
file(WRITE "${_payload_c}"
     "/* Generated from the payload directories by CMake - do not edit. */\n"
     "#include \"support_payload.h\"\n\n"
     "${_payload_blobs}\n"
     "const SupportPayloadFile support_payload[] = {\n${_payload_table}};\n\n"
     "const int support_payload_count = ${_payload_count};\n")
message(STATUS "RPCEmu: embedded ${_payload_count} guest support files")
list(APPEND RPCEMU_CORE_SOURCES "${_payload_c}")

add_library(rpcemu_core STATIC ${RPCEMU_CORE_SOURCES})

target_include_directories(rpcemu_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/slirp
    # The OPEN Bus co-processor card and its three CPU cores. PUBLIC because the
    # GUI's option parser names a core, and because the tests that link the core
    # include these headers by name.
    ${CMAKE_CURRENT_SOURCE_DIR}/copro
)

# Shared podule support code (UART, MIDI interface, ...) lives in podules/common,
# so device sources can include those headers by name (e.g. "n16550.h").
target_include_directories(rpcemu_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/podules/common
)

target_compile_definitions(rpcemu_core PUBLIC
    CONFIG_SLIRP
    RPCEMU_VERSION="${RPCEMU_VERSION}"
)

target_compile_definitions(rpcemu_core PRIVATE _DEFAULT_SOURCE)
target_compile_options(rpcemu_core PRIVATE -std=gnu11)

# MinGW defaults printf/scanf to the MSVCRT implementations, which lack C99
# conversions such as %zu and %lld. Select MinGW's ANSI-stdio implementations
# (public: affects headers included by GUI/tools translation units too).
if(WIN32)
    target_compile_definitions(rpcemu_core PUBLIC __USE_MINGW_ANSI_STDIO=1)
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_definitions(rpcemu_core PUBLIC _DEBUG)
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "ppc|ppc64|powerpc")
    target_compile_definitions(rpcemu_core PUBLIC _RPCEMU_BIG_ENDIAN)
endif()

target_link_libraries(rpcemu_core PUBLIC pthread ${CMAKE_DL_LIBS})

# Windows: Winsock (control sockets, SLiRP NAT, TCP modem, broadcast relay) and
# the IP Helper API (adapter enumeration in broadcast_relay.c).
if(WIN32)
    target_link_libraries(rpcemu_core PUBLIC ws2_32 iphlpapi winmm)
endif()

# SDL2 is needed by the podule sound-output pathway (common/sound_out_sdl2.c).
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(SDL2 sdl2)
endif()
if(SDL2_FOUND)
    target_include_directories(rpcemu_core PRIVATE ${SDL2_INCLUDE_DIRS})
    # pkg_check_modules() returns bare library names, so the search path has to
    # be given too (as the libusb block below does). Without it, a prefix the
    # linker does not already know about - Homebrew on arm64, say - fails with
    # "library 'SDL2main' not found" in anything that links the core.
    target_link_directories(rpcemu_core PUBLIC ${SDL2_LIBRARY_DIRS})
    target_link_libraries(rpcemu_core PUBLIC ${SDL2_LIBRARIES})
endif()

# Podule MIDI and sound-input backends: real ALSA pathways where available,
# stubs otherwise.
if(PkgConfig_FOUND)
    pkg_check_modules(ALSA alsa)
endif()
if(ALSA_FOUND)
    target_sources(rpcemu_core PRIVATE
        podules/common/midi_alsa.c
        podules/common/sound_alsain.c)
    target_include_directories(rpcemu_core PRIVATE ${ALSA_INCLUDE_DIRS})
    target_link_libraries(rpcemu_core PUBLIC ${ALSA_LIBRARIES})
    target_compile_definitions(rpcemu_core PRIVATE RPCEMU_MIDI_ALSA)
    message(STATUS "Podule MIDI + sound-in backend: ALSA")
else()
    target_sources(rpcemu_core PRIVATE
        podules/common/midi_stub.c
        podules/common/sound_in_null.c)
    message(STATUS "Podule MIDI + sound-in backend: stub (no ALSA)")
endif()

# USB passthrough (usb_host.c) needs libusb, which is optional. Without it the
# emulated controller is still there and a driver can still be developed against
# its registers, but there is nothing to plug into it, and the USB dialogue says
# so rather than offering an empty list.
if(PkgConfig_FOUND)
    pkg_check_modules(LIBUSB libusb-1.0)
endif()
if(LIBUSB_FOUND)
    target_include_directories(rpcemu_core PRIVATE ${LIBUSB_INCLUDE_DIRS})
    target_link_libraries(rpcemu_core PUBLIC ${LIBUSB_LIBRARIES})
    target_link_directories(rpcemu_core PUBLIC ${LIBUSB_LIBRARY_DIRS})
    target_compile_definitions(rpcemu_core PRIVATE RPCEMU_HAVE_LIBUSB)
    message(STATUS "USB passthrough: libusb ${LIBUSB_VERSION}")
elseif(RPCEMU_REQUIRE_LIBUSB)
    # Releases turn this on. Without it a missing libusb is a STATUS line in the
    # middle of a long configure log, and the build carries on and produces a
    # perfectly good emulator that silently cannot reach a single USB device.
    # That is exactly how the Windows and macOS releases came to ship without
    # passthrough while the Linux one had it.
    message(FATAL_ERROR
        "USB passthrough was required (RPCEMU_REQUIRE_LIBUSB=ON) but libusb-1.0 "
        "was not found.\n"
        "  Linux:   ./setup-build-env.sh (libusb-1.0-0-dev)\n"
        "  MSYS2:   pacman -S mingw-w64-ucrt-x86_64-libusb\n"
        "  macOS:   brew install libusb, or sudo port install libusb\n"
        "  MinGW cross: ./setup-cross-build-env.sh\n"
        "Configure with -DRPCEMU_REQUIRE_LIBUSB=OFF to build without it.")
else()
    message(STATUS "USB passthrough: not available (no libusb-1.0)")
endif()

# Expose the JIT test hooks (codegen_test_compile/_interp) for the differential
# flag tester. amd64 dynarec only; releases can disable with RPCEMU_BUILD_TESTS=OFF.
if(RPCEMU_BUILD_TESTS AND RPCEMU_DYNAREC AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64|aarch64|arm64|ARM64")
    target_compile_definitions(rpcemu_core PRIVATE RPCEMU_JIT_TEST)
endif()

if(RPCEMU_ENABLE_GHOSTPDL)
    if(DEFINED ENV{GHOSTPDL_PREFIX})
        set(_ghost_prefix "$ENV{GHOSTPDL_PREFIX}")
    else()
        set(_ghost_prefix "")
    endif()

    if(_ghost_prefix AND EXISTS "${_ghost_prefix}/include/ghostscript/iapi.h")
        target_include_directories(rpcemu_core PUBLIC "${_ghost_prefix}/include/ghostscript")
        target_compile_definitions(rpcemu_core PUBLIC CONFIG_GHOSTPDL)
        if(EXISTS "${_ghost_prefix}/lib/libgpdl.so" OR EXISTS "${_ghost_prefix}/lib/libgpdl.a")
            target_compile_definitions(rpcemu_core PUBLIC CONFIG_GHOSTPDL_PCL)
            target_link_directories(rpcemu_core PUBLIC "${_ghost_prefix}/lib")
            target_link_libraries(rpcemu_core PUBLIC gpdl)
        else()
            target_link_directories(rpcemu_core PUBLIC "${_ghost_prefix}/lib")
            target_link_libraries(rpcemu_core PUBLIC gs)
        endif()
    elseif(NOT CMAKE_CROSSCOMPILING AND EXISTS "/usr/include/ghostscript/iapi.h")
        target_include_directories(rpcemu_core PUBLIC /usr/include/ghostscript)
        target_compile_definitions(rpcemu_core PUBLIC CONFIG_GHOSTPDL)
        target_link_libraries(rpcemu_core PUBLIC gs)
    endif()
endif()

enable_language(CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_subdirectory(gui)

# Host-side HostCmd client (rpcemu-run / rpcemu-shell).
add_subdirectory(tools)

# qtPilot Probe Library

set(PROBE_SOURCES
    core/probe.cpp
    core/object_registry.cpp
    introspection/object_id.cpp
    introspection/variant_json.cpp
    introspection/meta_inspector.cpp
    introspection/signal_monitor.cpp
    introspection/event_capture.cpp
    introspection/qml_inspector.cpp
    introspection/model_navigator.cpp
    interaction/input_simulator.cpp
    interaction/modifier_parser.cpp
    interaction/item_targeting.cpp
    interaction/screenshot.cpp
    interaction/hit_test.cpp
    interaction/touch_simulator.cpp
    transport/websocket_server.cpp
    transport/notification_queue.cpp
    transport/jsonrpc_handler.cpp
    transport/discovery_broadcaster.cpp
    transport/transport_credentials.cpp
    transport/admission_server.cpp
    transport/network_policy.cpp
    transport/bind_policy.cpp
    api/response_envelope.cpp
    api/symbolic_name_map.cpp
    api/native_mode_api.cpp
    api/computer_use_mode_api.cpp
    api/chrome_mode_api.cpp
    interaction/key_name_mapper.cpp
    core/object_resolver.cpp
    accessibility/role_mapper.cpp
    accessibility/console_message_capture.cpp
    accessibility/accessibility_tree_walker.cpp
)

set(PROBE_HEADERS
    core/qtpilot_export.h
    core/probe.h
    core/probe_deferred_init.h
    core/injector.h
    core/glob_pattern.h
    core/object_registry.h
    core/object_resolver.h
    introspection/object_id.h
    introspection/variant_json.h
    introspection/meta_inspector.h
    introspection/signal_monitor.h
    introspection/event_capture.h
    introspection/qml_inspector.h
    introspection/model_navigator.h
    interaction/input_simulator.h
    interaction/modifier_parser.h
    interaction/item_targeting.h
    interaction/screenshot.h
    interaction/hit_test.h
    interaction/touch_simulator.h
    transport/websocket_server.h
    transport/notification_queue.h
    transport/jsonrpc_handler.h
    transport/discovery_broadcaster.h
    transport/transport_credentials.h
    transport/admission_server.h
    transport/network_policy.h
    transport/bind_policy.h
    api/error_codes.h
    api/response_envelope.h
    api/symbolic_name_map.h
    api/native_mode_api.h
    api/computer_use_mode_api.h
    api/chrome_mode_api.h
    interaction/key_name_mapper.h
    accessibility/role_mapper.h
    accessibility/console_message_capture.h
    accessibility/accessibility_tree_walker.h
)

# Platform-specific initialization entry points
if(WIN32)
    list(APPEND PROBE_SOURCES
        core/probe_init_windows.cpp
        core/child_injector_windows.cpp
    )
    list(APPEND PROBE_HEADERS
        core/child_injector_windows.h
    )
elseif(APPLE)
    # Covers macOS AND iOS. The file's internal guard admits both; on iOS only the
    # Q_COREAPP_STARTUP_FUNCTION path is reachable, which is what a linked probe
    # needs.
    list(APPEND PROBE_SOURCES core/probe_init_macos.cpp)
elseif(UNIX)
    # Covers Linux AND Android -- __linux__ is defined on Android, so the same
    # init compiles and its startup hook fires when the probe is linked in.
    list(APPEND PROBE_SOURCES core/probe_init_linux.cpp)
endif()

# WebAssembly: a page cannot listen on a port, so the socket transport (WebSocket server, admission
# server, UDP discovery and their policies) gives way to a bridge the page calls.
if(EMSCRIPTEN)
    foreach(_socket_part websocket_server discovery_broadcaster transport_credentials admission_server
                         network_policy bind_policy)
        list(REMOVE_ITEM PROBE_SOURCES transport/${_socket_part}.cpp)
        list(REMOVE_ITEM PROBE_HEADERS transport/${_socket_part}.h)
    endforeach()
    list(APPEND PROBE_SOURCES transport/js_bridge.cpp)
    list(APPEND PROBE_HEADERS transport/js_bridge.h)

    # The WebMCP adapter is plain JavaScript (tested with Node in tests/web); the bridge embeds it
    # as a raw string and runs it when it installs globalThis.qtpilot.
    set(_webmcp_js "${CMAKE_CURRENT_SOURCE_DIR}/transport/webmcp.js")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_webmcp_js}")
    file(READ "${_webmcp_js}" _webmcp_source)
    string(FIND "${_webmcp_source}" ")qtpilot_webmcp\"" _webmcp_delimiter)
    if(NOT _webmcp_delimiter EQUAL -1)
        message(FATAL_ERROR "transport/webmcp.js contains the raw-string delimiter )qtpilot_webmcp\"")
    endif()
    file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/transport/webmcp_source.h"
        "// Generated from transport/webmcp.js by src/probe/CMakeLists.txt; do not edit.\n"
        "#pragma once\n"
        "namespace qtPilot {\n"
        "inline constexpr char kWebMcpSource[] = R\"qtpilot_webmcp(${_webmcp_source})qtpilot_webmcp\";\n"
        "}  // namespace qtPilot\n")
endif()

# Injection requires a SHARED object to insert. Linking into an app (the only
# route on mobile) is better served by a STATIC library: no extra dynamic library
# to embed and code-sign inside an app bundle, and no runtime search path.
if(QTPILOT_PROBE_STATIC)
    add_library(qtPilot_probe STATIC
        ${PROBE_SOURCES}
        ${PROBE_HEADERS}
    )
else()
    add_library(qtPilot_probe SHARED
        ${PROBE_SOURCES}
        ${PROBE_HEADERS}
    )
endif()

if(EMSCRIPTEN)
    # RPC handlers report invalid requests with C++ exceptions; without these
    # flags Emscripten aborts the whole page instead of returning an error.
    target_compile_options(qtPilot_probe PRIVATE -fexceptions)
    target_link_options(qtPilot_probe INTERFACE -fexceptions)
endif()

# Set library properties
set_target_properties(qtPilot_probe PROPERTIES
    VERSION ${PROJECT_VERSION}
    SOVERSION ${PROJECT_VERSION_MAJOR}
    OUTPUT_NAME "qtPilot-probe-${QTPILOT_QT_VERSION_TAG}"
    EXPORT_NAME Probe
    DEBUG_POSTFIX "d"
)

# Define export macro for Windows DLL
target_compile_definitions(qtPilot_probe PRIVATE
    QTPILOT_PROBE_LIBRARY
)

if(QTPILOT_PROBE_STATIC)
    # PUBLIC: consumers must see this too, or QTPILOT_EXPORT expands to
    # __declspec(dllimport) against an archive and every exported symbol fails to
    # resolve. See the macro in core/probe.h.
    target_compile_definitions(qtPilot_probe PUBLIC QTPILOT_PROBE_STATIC_BUILD)

    # Force the whole archive into any consumer.
    #
    # This is load-bearing, not an optimization. The probe starts from a file-scope
    # Q_COREAPP_STARTUP_FUNCTION registration in core/probe_init_*.cpp, and a linker
    # pulls a member out of an archive only to resolve an undefined symbol that
    # something actually references. Nothing in a consuming app names that
    # registration, so a plain link drops the member: the app builds and runs
    # cleanly and the probe simply never starts -- exactly the symptom that
    # compiling this file out on iOS used to produce, moved from the preprocessor to
    # the link step. Putting it on the target's INTERFACE means a consumer cannot
    # get it wrong by writing an ordinary target_link_libraries().
    # Raw linker flags rather than $<LINK_LIBRARY:WHOLE_ARCHIVE,...>: that generator
    # expression is only valid in target_link_libraries(), so a library cannot use
    # it to describe itself. Naming the archive by path in INTERFACE_LINK_OPTIONS is
    # the form that works from this side. The archive ends up on the link line twice
    # (once here, once via the target), which is harmless -- the forced load
    # resolves every member, so the ordinary reference finds nothing left to pull.
    if(APPLE)
        target_link_options(qtPilot_probe INTERFACE
            "LINKER:-force_load,$<TARGET_FILE:qtPilot_probe>")
    elseif(MSVC)
        target_link_options(qtPilot_probe INTERFACE
            "/WHOLEARCHIVE:$<TARGET_FILE:qtPilot_probe>")
    else()
        target_link_options(qtPilot_probe INTERFACE
            "LINKER:--whole-archive" "$<TARGET_FILE:qtPilot_probe>"
            "LINKER:--no-whole-archive")
    endif()
endif()

# Version header, configured from PROJECT_VERSION so the two handlers that report
# a version cannot drift from the project or from each other again.
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/core/version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/core/version.h"
    @ONLY
)

# Include directories
target_include_directories(qtPilot_probe
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}>
        $<BUILD_INTERFACE:${CMAKE_CURRENT_BINARY_DIR}>
        $<INSTALL_INTERFACE:include/qtpilot>
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../
)

# Link Qt libraries
if(QT_VERSION_MAJOR EQUAL 6)
    target_link_libraries(qtPilot_probe
        PUBLIC
            Qt6::Core
            Qt6::Network
            Qt6::WebSockets
            Qt6::Widgets
        PRIVATE
            Qt6::CorePrivate
    )
    if(QTPILOT_HAS_QML)
        target_link_libraries(qtPilot_probe PUBLIC Qt6::Qml Qt6::Quick)
        target_compile_definitions(qtPilot_probe PUBLIC QTPILOT_HAS_QML)
    endif()
else()
    target_link_libraries(qtPilot_probe
        PUBLIC
            Qt5::Core
            Qt5::Network
            Qt5::WebSockets
            Qt5::Widgets
        PRIVATE
            Qt5::CorePrivate
    )
    if(QTPILOT_HAS_QML)
        target_link_libraries(qtPilot_probe PUBLIC Qt5::Qml Qt5::Quick)
        target_compile_definitions(qtPilot_probe PUBLIC QTPILOT_HAS_QML)
    endif()
endif()

if(TARGET Qt${QT_VERSION_MAJOR}::GuiPrivate)
    target_link_libraries(qtPilot_probe PRIVATE Qt${QT_VERSION_MAJOR}::GuiPrivate)
    target_compile_definitions(qtPilot_probe PRIVATE QTPILOT_HAS_GUI_PRIVATE)
endif()

# Windows: link shared injection utilities and Detours for child-process hooking
if(WIN32)
    target_link_libraries(qtPilot_probe PRIVATE qtPilot_shared detours)
endif()

# macOS: link CoreGraphics for CGPreflightScreenCaptureAccess (screenshot permission check)
#
# PUBLIC for a static probe: a consumer of an archive has to satisfy the archive's
# own undefined symbols, so a PRIVATE dependency here left the consumer's link
# short. For the shared probe PRIVATE is still right -- the dylib resolves its own.
if(APPLE)
    if(QTPILOT_PROBE_STATIC)
        # Resolve to the framework PATH rather than passing "-framework CoreGraphics".
        # That two-word flag survives target_link_libraries() fine, but it does not
        # survive a round trip through a semicolon list into the installed package
        # config: the space splits it, and CMake then reads "CoreGraphics" as a
        # library name and emits -lCoreGraphics, which does not exist.
        # No REQUIRED on find_library: that keyword needs CMake 3.18 and this
        # project supports 3.16.
        find_library(QTPILOT_COREGRAPHICS_FRAMEWORK CoreGraphics)
        if(NOT QTPILOT_COREGRAPHICS_FRAMEWORK)
            message(FATAL_ERROR "qtPilot: CoreGraphics framework not found")
        endif()
        target_link_libraries(qtPilot_probe PUBLIC ${QTPILOT_COREGRAPHICS_FRAMEWORK})
        list(APPEND _probe_static_extra_libs ${QTPILOT_COREGRAPHICS_FRAMEWORK})
    else()
        target_link_libraries(qtPilot_probe PRIVATE "-framework CoreGraphics")
    endif()
endif()

# Platform-specific configurations
if(UNIX AND NOT APPLE)
    find_package(X11)
    if(X11_FOUND AND X11_XTest_FOUND)
        if(QTPILOT_PROBE_STATIC)
            target_link_libraries(qtPilot_probe PUBLIC ${X11_LIBRARIES} ${X11_XTest_LIB})
            list(APPEND _probe_static_extra_libs ${X11_LIBRARIES} ${X11_XTest_LIB})
        else()
            target_link_libraries(qtPilot_probe PRIVATE ${X11_LIBRARIES} ${X11_XTest_LIB})
        endif()
        target_compile_definitions(qtPilot_probe PRIVATE QTPILOT_HAS_XTEST)
    endif()
endif()

# Non-Qt libraries a consumer of the STATIC probe must also link. Empty for a
# shared probe, which resolves these itself.
set(QTPILOT_PROBE_STATIC_EXTRA_LIBS "${_probe_static_extra_libs}" PARENT_SCOPE)

# Alias for use in parent project
add_library(qtPilot::Probe ALIAS qtPilot_probe)

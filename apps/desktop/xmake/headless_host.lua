function setup_headless_host_target(version_define, copy_usbmmidd_package)
    target("opl_crossdesk_host")
        set_kind("binary")
        set_basename("opl-crossdesk-host")
        set_languages("c++20")
        if is_mode("release") then
            set_strip("all")
        end
        add_defines("FMT_CONSTEVAL=", "ASIO_STANDALONE")
        add_packages("libyuv", "openssl3", "libsdl3", "nlohmann_json", "asio", "websocketpp")
        add_deps("rd_log", "desktop_common", "assets", "config_center", "minirtc",
            "path_manager", "screen_capturer", "speaker_capturer", "device_controller",
            "thumbnail", "tools", "crossdesk_wire", "crossdesk_file_browser", "privacy")
        add_includedirs("apps/desktop/src", "apps/desktop/src/gui",
            "apps/desktop/src/platform/common/input")
        add_files("apps/host/*.cpp", {defines = version_define})
        add_files("apps/desktop/src/gui/runtime/peer_event_handler.cpp", {defines = version_define})
        add_files("apps/desktop/src/network/lan/*.cpp",
            "apps/desktop/src/gui/runtime/*.cpp|peer_event_handler.cpp",
            "apps/desktop/src/gui/features/clipboard/*.cpp",
            "apps/desktop/src/gui/features/devices/*.cpp",
            "apps/desktop/src/gui/features/input/*.cpp",
            "apps/desktop/src/gui/features/file_transfer/file_transfer_manager.cpp",
            "apps/desktop/src/gui/features/gallery/gallery_storage.cpp",
            "apps/desktop/src/gui/features/settings/*.cpp",
            "apps/desktop/src/platform/common/gui/service_status_runtime.cpp")
        if is_plat("windows") then
            add_cxxflags("/bigobj")
            add_ldflags("/MANIFEST:EMBED", "/MANIFESTINPUT:" ..
                path.join(os.projectdir(), "apps/desktop/resources/windows/crossdesk_portable.manifest"),
                {force = true})
            add_deps("windows_unattended_config")
            add_deps("crossdesk_service", {inherit = false})
            after_build(copy_usbmmidd_package)
            add_includedirs("apps/desktop/src/platform/windows/service")
            add_files("apps/desktop/src/platform/windows/gui/runtime/windows_service_runtime.cpp",
                "apps/desktop/src/platform/windows/gui/runtime/unattended_local_host.cpp",
                "apps/desktop/src/platform/windows/service/autostart_control.cpp",
                "apps/desktop/src/platform/windows/service/autostart_state.cpp",
                "apps/desktop/src/platform/windows/service/local_host_channel.cpp",
                "apps/desktop/src/platform/windows/service/service_host.cpp",
                "apps/desktop/src/platform/windows/service/rdp_session_handoff.cpp",
                "apps/desktop/src/platform/windows/single_instance.cpp")
            add_syslinks("Wtsapi32", "Shell32", "Ole32", "Comctl32", "Iphlpapi",
                "Ws2_32", "Advapi32", "Userenv", "RuntimeObject")
        elseif is_plat("macosx") then
            add_files("apps/desktop/src/platform/macos/gui/runtime/cursor_state_provider_mac.mm",
                "apps/desktop/src/platform/macos/gui/runtime/mac_microphone_permission.mm",
                "apps/desktop/src/platform/macos/gui/runtime/mac_permission_runtime.mm")
            add_frameworks("Security", "UniformTypeIdentifiers", "ApplicationServices")
            add_ldflags("-Wl,-sectcreate,__TEXT,__info_plist," ..
                path.join(os.projectdir(), "apps/desktop/resources/macos/microphone_usage.plist"), {force = true})
        end
    target_end()
end

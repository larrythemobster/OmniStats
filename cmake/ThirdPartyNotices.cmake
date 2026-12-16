# Builds THIRD_PARTY_NOTICES.txt from the licenses of everything shipped in the installer:
# statically linked vcpkg ports, bundled fonts, Discord Social SDK and libcurl-impersonate runtimes.
function(omnistats_generate_third_party_notices output)
    set(ports asio brotli bzip2 curl freetype libpng libsodium nlohmann-json rmlui sdl2 sqlite3 zlib)
    set(share_dir "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/share")

    set(text "OmniStats third-party notices\n\nOmniStats includes the following third-party software. Each component is provided under the license reproduced below.\n")

    foreach(port IN LISTS ports)
        set(license_file "${share_dir}/${port}/copyright")
        if(NOT EXISTS "${license_file}")
            message(FATAL_ERROR "Missing license for shipped vcpkg port '${port}': ${license_file}")
        endif()
        file(READ "${license_file}" license)
        string(APPEND text "\n================================================================================\n${port} (statically linked)\n================================================================================\n\n${license}\n")
    endforeach()

    file(READ "${OMNISTATS_DISCORD_SDK_ROOT}/License-Notices.txt" discord_sdk_notices)
    string(APPEND text "\n================================================================================\nDiscord Social SDK ${OMNISTATS_DISCORD_SDK_VERSION} (runtime DLL)\n================================================================================\n\n${discord_sdk_notices}\n")

    file(GLOB font_licenses "${CMAKE_CURRENT_SOURCE_DIR}/resources/fonts/*-LICENSE.txt")
    list(SORT font_licenses)
    foreach(license_file IN LISTS font_licenses)
        get_filename_component(name "${license_file}" NAME)
        string(REPLACE "-LICENSE.txt" "" name "${name}")
        file(READ "${license_file}" license)
        string(APPEND text "\n================================================================================\n${name} font (bundled)\n================================================================================\n\n${license}\n")
    endforeach()

    set(runtime_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/licenses/libcurl-impersonate")
    string(APPEND text "\n================================================================================\nlibcurl-impersonate.dll and zlib.dll (runtime DLLs)\n================================================================================\n\nlibcurl-impersonate statically includes curl, BoringSSL, nghttp2, nghttp3, ngtcp2, brotli, zstd and zlib. The curl, brotli and zlib licenses appear above.\n")
    foreach(component curl-impersonate boringssl nghttp2 nghttp3 ngtcp2 zstd)
        set(license_file "${runtime_dir}/${component}.txt")
        if(NOT EXISTS "${license_file}")
            message(FATAL_ERROR "Missing runtime license: ${license_file}")
        endif()
        file(READ "${license_file}" license)
        string(APPEND text "\n--- ${component} ---\n\n${license}\n")
    endforeach()

    execute_process(
        COMMAND "${CARGO_EXECUTABLE}" metadata --format-version 1 --locked --filter-platform x86_64-pc-windows-msvc
        WORKING_DIRECTORY "${OMNISTATS_REPLAY_DIR}"
        OUTPUT_VARIABLE metadata
        RESULT_VARIABLE metadata_result
        ERROR_VARIABLE metadata_error
    )
    if(NOT metadata_result EQUAL 0)
        message(FATAL_ERROR "cargo metadata failed for replay-analysis: ${metadata_error}")
    endif()
    string(JSON package_count LENGTH "${metadata}" packages)
    math(EXPR last_package "${package_count} - 1")
    string(APPEND text "\n================================================================================\nReplay analysis Rust crates (statically linked)\n================================================================================\n")
    foreach(i RANGE ${last_package})
        string(JSON name GET "${metadata}" packages ${i} name)
        if(name STREQUAL "omnistats-replay-analysis")
            continue()
        endif()
        string(JSON version GET "${metadata}" packages ${i} version)
        string(JSON license ERROR_VARIABLE no_license GET "${metadata}" packages ${i} license)
        string(JSON manifest GET "${metadata}" packages ${i} manifest_path)
        get_filename_component(crate_dir "${manifest}" DIRECTORY)
        file(GLOB crate_licenses "${crate_dir}/LICENSE*" "${crate_dir}/LICENCE*" "${crate_dir}/COPYING*" "${crate_dir}/UNLICENSE")
        list(SORT crate_licenses)
        string(APPEND text "\n--- ${name} ${version} (${license}) ---\n")
        foreach(license_file IN LISTS crate_licenses)
            file(READ "${license_file}" license_text)
            string(APPEND text "\n${license_text}\n")
        endforeach()
    endforeach()

    file(WRITE "${output}" "${text}")
endfunction()

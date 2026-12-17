function(moex_add_app target_name source_file link_library)
    add_executable(${target_name} "${MOEX_SOURCE_ROOT}/apps/${source_file}")
    target_link_libraries(${target_name} PRIVATE ${link_library})
    target_compile_features(${target_name} PRIVATE cxx_std_20)
    if(MOEX_SOURCE_GIT_SHA)
        target_compile_definitions(${target_name} PRIVATE
            MOEX_SOURCE_GIT_SHA="${MOEX_SOURCE_GIT_SHA}"
            MOEX_BUILD_CONFIGURATION="$<CONFIG>"
            MOEX_CXX_COMPILER_ID="${CMAKE_CXX_COMPILER_ID}"
            MOEX_CXX_COMPILER_VERSION="${CMAKE_CXX_COMPILER_VERSION}")
    endif()
    set_target_properties(${target_name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${MOEX_APPS_BUILD_DIR}")
endfunction()

moex_add_app(moexctl moexctl_main.cpp moex_connector_host)
target_sources(moexctl PRIVATE "${MOEX_SOURCE_ROOT}/apps/moexctl.cpp")
moex_add_app(moex_connector_host_dtc_runner moex_connector_host_dtc_runner.cpp moex_connector_host)

# Read-only discovery for TEST qualification; its parser refuses publisher/order profiles.
moex_add_app(moex_qualification_resolver moex_qualification_resolver.cpp moex_connector_host)

moex_add_app(moex_full_order_log_dtc_runner moex_full_order_log_dtc_runner.cpp moex_connector_host)
target_sources(moex_full_order_log_dtc_runner PRIVATE "${MOEX_SOURCE_ROOT}/apps/moexctl.cpp")
target_link_libraries(moex_full_order_log_dtc_runner PRIVATE moex_full_order_log_capture)
moex_add_app(moex_fol_archive moex_fol_archive.cpp moex_full_order_log_capture)
moex_add_app(moex_fol_backfill_collector moex_fol_backfill_collector.cpp moex_full_order_log_capture)

moex_add_app(fol_flat_reader fol_flat_reader.cpp moex_connector_host)

# Read-only FAST multicast market data; independent of CGate.
moex_add_app(moex_fast_md_runner moex_fast_md_runner.cpp moex_fast_spectra)
moex_add_app(moex_asts_md_runner moex_asts_md_runner.cpp moex_fast_asts)
moex_add_app(moex_asts_replay_probe moex_asts_replay_probe.cpp moex_fast_asts)

moex_add_app(moex_twime_cert_runner twime_cert_runner.cpp moex_twime_trade)
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(LAUNCHER_SCRIPT_PATH "${MOEX_SOURCE_ROOT}/apps/moex_cert_runner.py")
configure_file("${MOEX_SOURCE_ROOT}/cmake/python_launcher.sh.in" "${MOEX_APPS_BUILD_DIR}/moex_cert_runner" @ONLY
    FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)

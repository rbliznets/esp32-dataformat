idf_component_register(SRCS "CFileSignature.cpp"
                    "CLittlefsSystem.cpp"
                    "CSpiffsSystem.cpp"
                    "CNvsSystem.cpp"
                    "COTASystem.cpp"
                    "CInflateStream.cpp"
                    "CBufferSystem.cpp"
                    "CStorageTrial.cpp"
                    "CJsonReadStream.cpp"
                    "CJsonConvertor.cpp"
                    "CDateTimeSystem.cpp"
                    "CCRC8.cpp"
                    "CCRC16.cpp"
                    INCLUDE_DIRS "include"
                    REQUIRES spiffs nvs_flash app_update nlohmann-json mbedtls esp_timer)
target_compile_options(${COMPONENT_LIB} PRIVATE -Os)
# Interpose on actual flash mutations even when a storage driver ignores a
# repair error. Outside the boot trial the wrappers forward unchanged.
target_link_libraries(${COMPONENT_LIB} INTERFACE
                      "-Wl,--wrap=esp_partition_write"
                      "-Wl,--wrap=esp_partition_write_raw"
                      "-Wl,--wrap=esp_partition_erase_range")
# CRC8/CRC16 are on the per-packet hot path - keep them at the project's global optimization level.
set_source_files_properties(CCRC8.cpp CCRC16.cpp PROPERTIES COMPILE_OPTIONS -O2)

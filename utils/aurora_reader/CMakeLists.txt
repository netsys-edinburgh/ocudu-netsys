# aurora_reader: attaches to an AURORA shared-memory segment and exports one CSV row per collection interval
# (port of OAI openair2/AURORA/aurora_reader.c). Optional infra sidecar collector (--infra-*).
# InfluxDB, per-UE and per-bearer output and the Aerial L1 scrape (--aerial-metrics-url), also linked by the unit tests.
add_library(aurora_reader_output STATIC aurora_reader_influx.c aurora_reader_names.c aurora_reader_cells.c aurora_reader_ue.c aurora_reader_rb.c
        aurora_reader_aerial.c)
target_include_directories(aurora_reader_output PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aurora_reader_output PUBLIC ocudu_aurora_common m Threads::Threads)
add_executable(aurora_reader aurora_reader.c)
target_link_libraries(aurora_reader aurora_reader_output ocudu_aurora_common ocudu_aurora_infra m)
install(TARGETS aurora_reader RUNTIME)

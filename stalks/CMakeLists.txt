cmake_minimum_required(VERSION 3.20)
project(stalks CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(stalks_core
    src/boundary.cpp
    src/position.cpp
    src/encoding.cpp
    src/labeled.cpp
    src/moves.cpp
    src/canon.cpp
    src/collections.cpp
    src/graph.cpp
    src/savefile.cpp
    src/packed_io.cpp
    src/winnability.cpp
    src/specfile.cpp
    src/analyze.cpp
    src/json.cpp
)
target_include_directories(stalks_core PUBLIC src)

# The native registry (collections.cpp) and tools/genome_defs.cpp read the live
# collectionElements.json at runtime via collectionElementsJson() -- no generated copy. Defining
# this path is also what switches collections.cpp off collection_elements.generated.hpp, which
# only the WASM build (build_wasm.bat, no filesystem path) still compiles in.
get_filename_component(STALKS_COLLECTION_ELEMENTS_JSON
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/data/collectionElements.json" ABSOLUTE)
target_compile_definitions(stalks_core PRIVATE
    STALKS_COLLECTION_ELEMENTS_JSON="${STALKS_COLLECTION_ELEMENTS_JSON}")

# The sources several tools share (genome machinery, registry-audit helpers), compiled once
# instead of once per tool that uses them.
add_library(stalks_tools STATIC
    tools/alpha_genome.cpp
    tools/genome_defs.cpp
    tools/double_crit_genome.cpp
    tools/registry_audit_common.cpp
)
target_link_libraries(stalks_tools PUBLIC stalks_core)

add_executable(stalks_tests tests/test_main.cpp)
target_link_libraries(stalks_tests PRIVATE stalks_core)

# Every target, for the warning flags at the bottom. stalks_tool() appends to it, so a new tool
# cannot silently build without them.
set(STALKS_ALL_TARGETS stalks_core stalks_tools stalks_tests)

# One tool = tools/<name>.cpp. Linking stalks_tools costs a tool nothing it does not use.
function(stalks_tool name)
    add_executable(${name} tools/${name}.cpp)
    target_link_libraries(${name} PRIVATE stalks_tools)
    set(STALKS_ALL_TARGETS ${STALKS_ALL_TARGETS} ${name} PARENT_SCOPE)
endfunction()

foreach(tool
    audit_registry
    audit_registry_necessity
    audit_registry_redundancy
    audit_registry_unjustified
    audit_yellow_bases
    check_candidates
    check_ttree_extras
    classify_candidates
    collect_alpha_genetics
    debug_spec_order
    double_crit_candidates_report
    double_crit_probe
    dump_child_nimbers
    dump_master_meta
    dump_registry_for_ttree_check
    dump_token_life
    explain_move
    find_child_parents
    find_yellow_candidates
    genome_for_reps
    merge_specs
    nimber_vector
    probe_dupe_nodes
    query_movetype
    query_position
    quick_reduction_counts
    region_frequency
    rep_min_spots
    save_digest
    save_spec
    unregistered_double_crit_regions
    unregistered_left_sides
    verify_registry_shrink
    verify_spec_count
    win_solve
    winning_tree
    yellow_check
)
    stalks_tool(${tool})
endforeach()

if(MSVC)
    foreach(tgt ${STALKS_ALL_TARGETS})
        target_compile_options(${tgt} PRIVATE /W4 /permissive- /utf-8)
    endforeach()
else()
    foreach(tgt ${STALKS_ALL_TARGETS})
        target_compile_options(${tgt} PRIVATE -Wall -Wextra)
    endforeach()
endif()

enable_testing()
add_test(NAME core COMMAND stalks_tests)

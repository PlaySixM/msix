# ABI checks for msix_rt 0.1 (Assignment C001). Added by src/runtime/CMakeLists.txt.
if(NOT MSVC)
    message(FATAL_ERROR "The msix_runtime ABI checks currently require MSVC (Windows x64).")
endif()




# 1. A provider written in C11, built as a DLL (exports msix_rt_provider_open).
add_library(msix_rt_check_provider SHARED abi_check_provider.c)
set_target_properties(msix_rt_check_provider PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_compile_options(msix_rt_check_provider PRIVATE ${MSIX_RT_STRICT_C})
target_include_directories(msix_rt_check_provider PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(msix_rt_check_provider PRIVATE msix::runtime_abi)

# 2. A C++20 consumer that loads it. /Zc:__cplusplus here; the negative test below
#    uses the default (_MSVC_LANG path), so both language-level detections are covered.
add_executable(msix_rt_abi_check abi_check_cpp.cpp)
set_target_properties(msix_rt_abi_check PROPERTIES CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(msix_rt_abi_check PRIVATE ${MSIX_RT_STRICT_CXX} /Zc:__cplusplus)
target_include_directories(msix_rt_abi_check PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(msix_rt_abi_check PRIVATE msix::runtime_abi)
add_dependencies(msix_rt_abi_check msix_rt_check_provider)

# 3. Compile-only checks: C17 and C++14, each under a hostile #pragma pack(1).
add_library(msix_rt_compile_checks OBJECT abi_compile_c17.c abi_compile_cpp14.cpp)
set_target_properties(msix_rt_compile_checks PROPERTIES
    C_STANDARD 17 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF
    CXX_STANDARD 14 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_compile_options(msix_rt_compile_checks PRIVATE
    $<$<COMPILE_LANGUAGE:C>:${MSIX_RT_STRICT_C}>
    $<$<COMPILE_LANGUAGE:CXX>:${MSIX_RT_STRICT_CXX}>)
target_include_directories(msix_rt_compile_checks PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(msix_rt_compile_checks PRIVATE msix::runtime_abi)

# 4. Must-not-compile check, built only by its test.
add_executable(msix_rt_abi_negative_noexcept EXCLUDE_FROM_ALL abi_negative_noexcept.cpp)
set_target_properties(msix_rt_abi_negative_noexcept PROPERTIES CXX_STANDARD 17 CXX_STANDARD_REQUIRED ON)
target_compile_options(msix_rt_abi_negative_noexcept PRIVATE /permissive-)
target_link_libraries(msix_rt_abi_negative_noexcept PRIVATE msix::runtime_abi)

add_test(NAME runtime.abi.smoke
    COMMAND msix_rt_abi_check $<TARGET_FILE:msix_rt_check_provider>)
add_test(NAME runtime.abi.negative_noexcept
    COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --config $<CONFIG>
            --target msix_rt_abi_negative_noexcept)
# Passes only if the build fails for the expected reason (C2440: no conversion from a
# potentially-throwing function to a noexcept function pointer).
# MSVC: C2440. clang-cl: "incompatible function pointer types" / "assigning to ... from incompatible type".
set_tests_properties(runtime.abi.negative_noexcept PROPERTIES PASS_REGULAR_EXPRESSION "C2440|incompatible")

# 5. Optional second compiler for the C layout check, if clang-cl is installed.
find_program(MSIX_RT_CLANG_CL clang-cl)
if(MSIX_RT_CLANG_CL)
    add_test(NAME runtime.abi.clang_cl_layout
        COMMAND ${MSIX_RT_CLANG_CL} /nologo /c /std:c11 /W4 /WX
                /I${PROJECT_SOURCE_DIR}/include /I${CMAKE_CURRENT_SOURCE_DIR}
                /Fo${CMAKE_CURRENT_BINARY_DIR}/clang_cl_c17.obj ${CMAKE_CURRENT_SOURCE_DIR}/abi_compile_c17.c)
else()
    message(STATUS "clang-cl not found: runtime.abi.clang_cl_layout is not registered")
endif()

set_tests_properties(runtime.abi.smoke PROPERTIES TIMEOUT 60)
set_tests_properties(runtime.abi.negative_noexcept PROPERTIES TIMEOUT 300)

# 6. Compile-only check: MSVC default C mode (no C_STANDARD), for the pre-C11 fallback.
add_library(msix_rt_compile_c_default OBJECT abi_compile_c_default.c)
if(CMAKE_C_COMPILER_ID STREQUAL "Clang")
    # clang-cl defaults to C17; force C99 so the pre-C11 fallback is exercised there too.
    target_compile_options(msix_rt_compile_c_default PRIVATE /clang:-std=c99)
endif()
target_compile_options(msix_rt_compile_c_default PRIVATE ${MSIX_RT_STRICT_C})
target_link_libraries(msix_rt_compile_c_default PRIVATE msix::runtime_abi)

# ---- C002: conformance suite --------------------------------------------------------------
add_library(msix_rt_conformance_lib STATIC conformance/conformance.cpp)
target_include_directories(msix_rt_conformance_lib PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/conformance)
target_link_libraries(msix_rt_conformance_lib PUBLIC msix::runtime_sdk)
target_compile_options(msix_rt_conformance_lib PRIVATE ${MSIX_RT_STRICT_CXX})

add_executable(msix_rt_conformance conformance/runner.cpp)
target_link_libraries(msix_rt_conformance PRIVATE msix_rt_conformance_lib)
target_compile_options(msix_rt_conformance PRIVATE ${MSIX_RT_STRICT_CXX})

if(TARGET msix_rt_example_cpp_provider)
    add_test(NAME runtime.conformance.cpp_provider
        COMMAND msix_rt_conformance $<TARGET_FILE:msix_rt_example_cpp_provider> --require-full
                --json ${CMAKE_CURRENT_BINARY_DIR}/conformance_cpp_provider_$<CONFIG>.json)
    add_test(NAME runtime.conformance.minimal_c_provider
        COMMAND msix_rt_conformance $<TARGET_FILE:msix_rt_example_minimal_c_provider>
                --json ${CMAKE_CURRENT_BINARY_DIR}/conformance_minimal_c_$<CONFIG>.json)
    set_tests_properties(runtime.conformance.cpp_provider runtime.conformance.minimal_c_provider PROPERTIES TIMEOUT 120)
endif()

# Sensitivity: the suite must FAIL deliberately broken providers, on the matching scenario.
if(TARGET msix_rt_example_minimal_c_provider)
    set(_bug_ids 1 2 3 4 5)
    set(_bug_names slot_reuse no_thread_check keep_on_reload callback_after_stop no_size_check)
    set(_bug_expect "FAIL  ent.no_slot_reuse_and_capacity" "FAIL  thr.wrong_thread" "FAIL  wld.repeated_reloads"
                    "FAIL  re.stop_inside_callback" "FAIL  arg.entities")
    foreach(i RANGE 0 4)
        list(GET _bug_ids ${i} _id)
        list(GET _bug_names ${i} _name)
        list(GET _bug_expect ${i} _expect)
        set(_target msix_rt_broken_provider_${_name})
        add_library(${_target} SHARED ${MSIX_RUNTIME_ROOT}/examples/runtime/minimal_c_provider/minimal_c_provider.c)
        set_target_properties(${_target} PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
        target_link_libraries(${_target} PRIVATE msix::runtime_abi)
        target_compile_definitions(${_target} PRIVATE MINIMAL_PROVIDER_TEST_CONTROL=1 MINIMAL_PROVIDER_BUG=${_id})
        add_test(NAME runtime.conformance.detects_${_name}
            COMMAND msix_rt_conformance $<TARGET_FILE:${_target}>)
        set_tests_properties(runtime.conformance.detects_${_name} PROPERTIES
            PASS_REGULAR_EXPRESSION "${_expect}" TIMEOUT 120)
    endforeach()
endif()

# ---- C002: consumer SDK unit tests ----------------------------------------------------------
add_executable(msix_rt_sdk_tests sdk_tests.cpp)
target_link_libraries(msix_rt_sdk_tests PRIVATE msix::runtime_sdk)
target_compile_options(msix_rt_sdk_tests PRIVATE ${MSIX_RT_STRICT_CXX})
if(TARGET msix_rt_example_cpp_provider)
    add_dependencies(msix_rt_sdk_tests msix_rt_example_cpp_provider)
    add_test(NAME runtime.sdk.consumer_helpers
        COMMAND msix_rt_sdk_tests $<TARGET_FILE:msix_rt_example_cpp_provider>)
    set_tests_properties(runtime.sdk.consumer_helpers PROPERTIES TIMEOUT 120)
endif()

# sdk/entity_lifecycle.hpp against a simulated script host, no game.
add_executable(msix_rt_entity_lifecycle_tests entity_lifecycle_tests.cpp)
target_link_libraries(msix_rt_entity_lifecycle_tests PRIVATE msix::runtime_sdk)
target_compile_options(msix_rt_entity_lifecycle_tests PRIVATE ${MSIX_RT_STRICT_CXX})
add_test(NAME runtime.sdk.entity_lifecycle COMMAND msix_rt_entity_lifecycle_tests)
set_tests_properties(runtime.sdk.entity_lifecycle PROPERTIES TIMEOUT 120)

# ---- Cross-compiler ABI checks ---------------------------------------------------------------
# Point MSIX_RT_PEER_BIN_DIR at the bin/ folder of a build tree made with the other compiler
# (MSVC <-> clang-cl). This tree's consumers then load the peer's providers, built with a
# different compiler, CRT linkage and code generator, through the C ABI.
set(MSIX_RT_PEER_BIN_DIR "" CACHE PATH "bin/ folder of a peer build tree (other compiler)")
if(MSIX_RT_PEER_BIN_DIR)
    set(_peer ${MSIX_RT_PEER_BIN_DIR}/$<CONFIG>)
    add_test(NAME runtime.cross.abi_smoke COMMAND msix_rt_abi_check ${_peer}/msix_rt_check_provider.dll)
    add_test(NAME runtime.cross.conformance.cpp_provider
        COMMAND msix_rt_conformance ${_peer}/msix_rt_example_cpp_provider.dll --require-full)
    add_test(NAME runtime.cross.conformance.minimal_c_provider
        COMMAND msix_rt_conformance ${_peer}/msix_rt_example_minimal_c_provider.dll)
    add_test(NAME runtime.cross.sdk COMMAND msix_rt_sdk_tests ${_peer}/msix_rt_example_cpp_provider.dll)
    set_tests_properties(runtime.cross.abi_smoke runtime.cross.conformance.cpp_provider
        runtime.cross.conformance.minimal_c_provider runtime.cross.sdk PROPERTIES TIMEOUT 120 LABELS cross)
endif()

# ---- C002 phase 4: SynthApp end to end --------------------------------------------------------
add_library(msix_rt_conformance_consumer SHARED conformance/consumer_dll.cpp)
target_link_libraries(msix_rt_conformance_consumer PRIVATE msix_rt_conformance_lib)
target_compile_options(msix_rt_conformance_consumer PRIVATE ${MSIX_RT_STRICT_CXX})

if(TARGET msix_rt_synthapp)
    set(_check ${CMAKE_CURRENT_SOURCE_DIR}/check_output.cmake)
    set(_dir ${CMAKE_CURRENT_BINARY_DIR}/synthapp)
    file(MAKE_DIRECTORY ${_dir})

    # 1. Demo consumer through SynthApp's bootstrap; deterministic across two runs.
    file(GENERATE OUTPUT ${_dir}/demo_args_$<CONFIG>.txt CONTENT
"--headless
--ticks
600
--seed
7
--trace
@TRACE@
--plugin
$<TARGET_FILE:msix_rt_synthapp_provider>
--plugin-args
consumer=$<TARGET_FILE:msix_rt_synthapp_demo_consumer>|trusted=$<TARGET_FILE_DIR:msix_rt_synthapp_demo_consumer>|consumer-args=trace
")
    file(WRITE ${_dir}/demo_expect.txt
"provider msix.synthapp 0.2.0
character archetype synth.human features 0x[0-9a-f]+ params 13
character archetype synth.robot features 0x[0-9a-f]+ params 2
local appearance readback: E_UNSUPPORTED
place property.house_12 kind 2 flags 0x2 state 0
appearance issue: face.jaw code 1
appearance issue: body.height code 5
appearance issue: acc.glasses code 4
appearance issue: face.eyes code 3
apply_appearance E_INVALID_ARGUMENT
entity lost .E_NOT_FOUND.: synth.human, re-creating closer
place event 2 property.house_12
place event 5 interior.apartment_03 instance 42 OK
world lost
world ready
place event 5 interior.garage_01 instance 7 OK
place event 5  instance 0 OK
chat open: keyboard captured
chat closed
render sink detached
summary created=[0-9]+ lost=[1-9][0-9]* recreated=[1-9][0-9]* presented=[1-9][0-9]* appearance_issues=[1-9][0-9]* readback_ok=[1-9][0-9]* place_events=[0-9]+ transitions=3 world_changes=[1-9][0-9]* overlays=[1-9][0-9]* inputs=[1-9][0-9]* consumed=[1-9][0-9]* violations=0 callbacks_while_stopped=0
synthapp. summary ticks=600
")
    add_test(NAME runtime.synthapp.demo
        COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:msix_rt_synthapp> -DARGS_FILE=${_dir}/demo_args_$<CONFIG>.txt
                -DEXPECT_FILE=${_dir}/demo_expect.txt -DTRACE_A=${_dir}/trace_a_$<CONFIG>.jsonl
                -DTRACE_B=${_dir}/trace_b_$<CONFIG>.jsonl -P ${_check})

    # 2. The full conformance suite inside SynthApp (T1), test mode.
    file(GENERATE OUTPUT ${_dir}/conf_args_$<CONFIG>.txt CONTENT
"--headless
--test-mode
--ticks
0
--plugin
$<TARGET_FILE:msix_rt_synthapp_provider>
--plugin-args
test-control|consumer=$<TARGET_FILE:msix_rt_conformance_consumer>|trusted=$<TARGET_FILE_DIR:msix_rt_conformance_consumer>|consumer-args=json=${_dir}/conformance_$<CONFIG>.json
")
    file(WRITE ${_dir}/conf_expect.txt
"conformance: msix.synthapp
PASS  chr.contract
PASS  plc.contract
[0-9]+ passed, 0 failed, 0 skipped .0 for capabilities not offered.; multiplayer-basic profile: offered
")
    add_test(NAME runtime.synthapp.conformance
        COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:msix_rt_synthapp> -DARGS_FILE=${_dir}/conf_args_$<CONFIG>.txt
                -DEXPECT_FILE=${_dir}/conf_expect.txt -P ${_check})
    set_tests_properties(runtime.synthapp.demo runtime.synthapp.conformance PROPERTIES TIMEOUT 300)
endif()

if(TARGET msix_rt_provider_template)
    add_test(NAME runtime.conformance.provider_template
        COMMAND msix_rt_conformance $<TARGET_FILE:msix_rt_provider_template> --require-full)
    set_tests_properties(runtime.conformance.provider_template PROPERTIES TIMEOUT 120)
endif()

# ---- C003: process-isolation validation (UI_ISOLATION_REPORT.md) ----------------------------
# The probe is self-contained (static CRT) so it runs from a folder only the AppContainer may read.
add_executable(msix_rt_isolation_probe isolation/isolation_probe.cpp)
set_target_properties(msix_rt_isolation_probe PROPERTIES
    OUTPUT_NAME isolation_probe
    MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
target_compile_options(msix_rt_isolation_probe PRIVATE ${MSIX_RT_STRICT_CXX})
target_compile_definitions(msix_rt_isolation_probe PRIVATE UNICODE _UNICODE)
target_compile_features(msix_rt_isolation_probe PRIVATE cxx_std_20)

add_executable(msix_rt_isolation_validation isolation/isolation_validation.cpp)
target_link_libraries(msix_rt_isolation_validation PRIVATE msix_runtime_ui_bridge)
target_compile_options(msix_rt_isolation_validation PRIVATE ${MSIX_RT_STRICT_CXX})
add_dependencies(msix_rt_isolation_validation msix_rt_isolation_probe)
add_test(NAME runtime.ui.isolation COMMAND msix_rt_isolation_validation)
set_tests_properties(runtime.ui.isolation PROPERTIES TIMEOUT 120 LABELS ui)

# ---- C003: application-side UI bridge against the synthetic peer ------------------------------
add_executable(msix_rt_ui_bridge_tests ui_bridge/ui_bridge_tests.cpp)
target_link_libraries(msix_rt_ui_bridge_tests PRIVATE msix_runtime_ui_bridge)
target_compile_options(msix_rt_ui_bridge_tests PRIVATE ${MSIX_RT_STRICT_CXX})
if(TARGET synthetic_ui_peer)
    add_dependencies(msix_rt_ui_bridge_tests synthetic_ui_peer)
endif()
add_test(NAME runtime.ui.bridge COMMAND msix_rt_ui_bridge_tests)
set_tests_properties(runtime.ui.bridge PROPERTIES TIMEOUT 300 LABELS ui)

# ---- C010: UI overlay over a game window, and the host input link ------------------------------
add_executable(msix_rt_overlay_tests ui_overlay/overlay_tests.cpp)
target_link_libraries(msix_rt_overlay_tests PRIVATE msix_runtime_ui_bridge)
target_compile_options(msix_rt_overlay_tests PRIVATE ${MSIX_RT_STRICT_CXX})
add_test(NAME runtime.ui.overlay COMMAND msix_rt_overlay_tests)
set_tests_properties(runtime.ui.overlay PROPERTIES TIMEOUT 120 LABELS ui)
# Only which window it follows and stays in front of: shows nothing on the user's desktop.
add_test(NAME runtime.ui.overlay_logic COMMAND msix_rt_overlay_tests --private-desktop)
set_tests_properties(runtime.ui.overlay_logic PROPERTIES TIMEOUT 60 LABELS ui)
add_executable(msix_rt_ui_policy_tests ui_overlay/ui_policy_tests.cpp)
target_link_libraries(msix_rt_ui_policy_tests PRIVATE msix_runtime_ui_bridge)
target_compile_options(msix_rt_ui_policy_tests PRIVATE ${MSIX_RT_STRICT_CXX})
add_test(NAME runtime.ui.policy COMMAND msix_rt_ui_policy_tests)
set_tests_properties(runtime.ui.policy PROPERTIES TIMEOUT 60)

# ---- C003: the UI bridge inside SynthApp (T1 consumer, synthetic peer, AppContainer) ----------
if(TARGET msix_rt_synthapp AND TARGET msix_rt_synthapp_ui_consumer)
    set(_dir ${CMAKE_CURRENT_BINARY_DIR}/synthapp)
    file(GENERATE OUTPUT ${_dir}/ui_args_$<CONFIG>.txt CONTENT
"--headless
--mouse-script
--ticks
600
--plugin
$<TARGET_FILE:msix_rt_synthapp_provider>
--plugin-args
consumer=$<TARGET_FILE:msix_rt_synthapp_ui_consumer>|trusted=$<TARGET_FILE_DIR:msix_rt_synthapp_ui_consumer>|consumer-args=peer=$<TARGET_FILE:synthetic_ui_peer>,stage,pace,crash=300
")
    file(WRITE ${_dir}/ui_expect.txt
"host ready: synthetic-ui-peer .SIMULATED, not CEF.
view ready: hud
view ready: chat
bridge hud: [^\n]*\"event\":\"echo\",\"data\":[^\n]*\"health\":87
cursor hand
focus -> hud
bridge hud: [^\n]*\"event\":\"click\",\"x\":30,\"y\":30,\"button\":1
bridge hud: [^\n]*\"event\":\"key\",\"vk\":72
bridge hud: [^\n]*\"event\":\"text\",\"text\":\"h\"
focus -> none
cursor ibeam
chat resized to 300x70
killing the UI host
host lost
composited HUD pixel differs from the sky: OK
summary sessions=2 [^\n]*clicks=2 keys=2 texts=2 [^\n]*consumed=[1-9][0-9]* [^\n]*composited=1 protocol_errors=0
")
    add_test(NAME runtime.synthapp.ui
        COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:msix_rt_synthapp> -DARGS_FILE=${_dir}/ui_args_$<CONFIG>.txt
                -DEXPECT_FILE=${_dir}/ui_expect.txt -P ${CMAKE_CURRENT_SOURCE_DIR}/check_output.cmake)
    set_tests_properties(runtime.synthapp.ui PROPERTIES TIMEOUT 120 LABELS ui)
endif()

# ---- C003: A006 gameplay data -> runtime capabilities, inside SynthApp ------------------------
if(TARGET msix_rt_synthapp AND TARGET msix_rt_synthapp_mapping_consumer)
    set(_dir ${CMAKE_CURRENT_BINARY_DIR}/synthapp)
    file(GENERATE OUTPUT ${_dir}/map_args_$<CONFIG>.txt CONTENT
"--headless
--ticks
400
--plugin
$<TARGET_FILE:msix_rt_synthapp_provider>
--plugin-args
consumer=$<TARGET_FILE:msix_rt_synthapp_mapping_consumer>|trusted=$<TARGET_FILE_DIR:msix_rt_synthapp_mapping_consumer>|consumer-args=data=${MSIX_RUNTIME_ROOT}/examples/runtime/synthapp/data
")
    file(WRITE ${_dir}/map_expect.txt
"binding problem: synth.human eye_color: parameter colour.eyes not offered
binding problem: synth.human hair_colors: hair colour, highlight and facial-hair colour differ; A006 has one count, so hair_colors is the smallest .0.
binding problem: synth.human facial_hair_opacity: not bound; A006 cannot mark it unsupported
capabilities human: [^\n]*\"skin_tones\":6,\"eye_colors\":0,\"hair_styles\":4,\"hair_colors\":0[^\n]*\"torso\":{\"max_drawable\":2,\"max_texture\":0}[^\n]*\"max_tattoos\":0
capabilities robot: [^\n]*\"skin_tones\":4[^\n]*\"antenna\":{\"max_drawable\":1
appearance_human_ok.json: accepted, 11 values for synth.human
appearance_human_ok.json: applied
appearance_human_unsupported.json: rejected /eye_color .unsupported.
appearance_human_unsupported.json: rejected /hair/highlight .unsupported.
appearance_human_unsupported.json: rejected /clothing/0/texture .unsupported.
appearance_human_unsupported.json: rejected /tattoos/0 .unsupported.
appearance_human_unsupported.json: rejected /extensions/vendor.custom .unsupported.
appearance_human_range.json: rejected /skin_tone .out of range.
appearance_human_range.json: rejected /face/morphs/jaw .out of range.
appearance_human_range.json: rejected /clothing/0/drawable .out of range.
appearance_human_range.json: rejected /clothing/1/slot .unsupported.
appearance_robot_ok.json: accepted, 2 values for synth.robot
appearance_human_change.json .after creation.: provider issue 5 at /body/height
place interior.garage_01 instance ec12abc10d9f663d isolated changes-world
place interior.garage_01 instance a9b5ea4ba24f3d7c isolated changes-world
rejected instance_id .invalid: does not match
rejected /instance_mode .unsupported: the interior cannot be instanced.
rejected /interior_id .unsupported: not available in this application build.
property_unknown.json .property:shop.mall.3.: rejected /interior_id .unsupported.
entered interior.garage_01 instance ec12abc10d9f663d
summary documents=4 accepted=2 rejected=2 rejections=15 applied=2 provider_issues=1 properties=7 entered=1
")
    add_test(NAME runtime.synthapp.mapping
        COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:msix_rt_synthapp> -DARGS_FILE=${_dir}/map_args_$<CONFIG>.txt
                -DEXPECT_FILE=${_dir}/map_expect.txt -P ${CMAKE_CURRENT_SOURCE_DIR}/check_output.cmake)
    set_tests_properties(runtime.synthapp.mapping PROPERTIES TIMEOUT 120)
endif()

add_executable(msix_rt_gameplay_mapping_tests gameplay_mapping_tests.cpp)
target_link_libraries(msix_rt_gameplay_mapping_tests PRIVATE msix::runtime_sdk)
target_compile_options(msix_rt_gameplay_mapping_tests PRIVATE ${MSIX_RT_STRICT_CXX})
add_test(NAME runtime.sdk.gameplay_mapping COMMAND msix_rt_gameplay_mapping_tests)
set_tests_properties(runtime.sdk.gameplay_mapping PROPERTIES TIMEOUT 60)

# ---- C004: real CEF UI hosts inside SynthApp (needs MSIX_RUNTIME_WITH_CEF_UI_HOST) --------------
if(MSIX_RUNTIME_WITH_CEF_UI_HOST AND TARGET msix_rt_synthapp_cef_demo)
    set(_dir ${CMAKE_CURRENT_BINARY_DIR}/synthapp)
    file(MAKE_DIRECTORY ${_dir})
    file(GENERATE OUTPUT ${_dir}/c004_args_$<CONFIG>.txt CONTENT
"--headless
--gpu
--no-scripted-input
--size
1280x720
--ticks
40000
--plugin
$<TARGET_FILE:msix_rt_synthapp_provider>
--plugin-args
consumer=$<TARGET_FILE:msix_rt_synthapp_cef_demo>|trusted=$<TARGET_FILE_DIR:msix_rt_synthapp_cef_demo>|consumer-args=host=$<TARGET_FILE:msix_cef_ui_host>,script,pace,shots=${CMAKE_BINARY_DIR}/c004_screenshots/$<CONFIG>
")
    file(WRITE ${_dir}/c004_expect.txt
"menus UI host ready: cef 
hud UI host ready: cef 
PASS menus: [0-9]+ processes, [0-9]+ in the AppContainer at Low integrity, 0 windows on the user's desktop
PASS hud: [0-9]+ processes, [0-9]+ in the AppContainer at Low integrity, 0 windows on the user's desktop
PASS HUD: 
PASS mouse reaches the page
PASS keyboard: typed 123, Tab x5, Enter -> bank.deposit
PASS UI closed by the page
PASS inventory rendered
PASS character creator: characters.create . select
PASS recovery: menus UI host restarted
scenario complete: all checks passed
summary passes=[0-9]+ failures=0
")
    add_test(NAME runtime.cef.synthapp
        COMMAND ${CMAKE_COMMAND} -DEXE=$<TARGET_FILE:msix_rt_synthapp> -DARGS_FILE=${_dir}/c004_args_$<CONFIG>.txt
                -DEXPECT_FILE=${_dir}/c004_expect.txt -P ${CMAKE_CURRENT_SOURCE_DIR}/check_output.cmake)
    set_tests_properties(runtime.cef.synthapp PROPERTIES TIMEOUT 600 LABELS "ui;cef")
endif()
# The UI host's --content-root check (a server's downloaded page): no game, window or GPU needed.
if(MSIX_RUNTIME_WITH_CEF_UI_HOST)
    add_test(NAME runtime.ui.content_root
        COMMAND ${CMAKE_COMMAND} -DHOST=$<TARGET_FILE:msix_cef_ui_host> -DWORK=${CMAKE_CURRENT_BINARY_DIR}/content_root_$<CONFIG>
                -P ${CMAKE_CURRENT_SOURCE_DIR}/ui_content_root.cmake)
    set_tests_properties(runtime.ui.content_root PROPERTIES TIMEOUT 120)
    # The real CEF host against a device on every adapter of this machine (no window).
    add_executable(msix_rt_cef_gpu_tests ui_gpu/cef_gpu_tests.cpp)
    target_link_libraries(msix_rt_cef_gpu_tests PRIVATE msix_runtime_ui_bridge)
    target_compile_options(msix_rt_cef_gpu_tests PRIVATE ${MSIX_RT_STRICT_CXX})
    add_dependencies(msix_rt_cef_gpu_tests msix_cef_ui_host)
    add_test(NAME runtime.ui.cef_gpu COMMAND msix_rt_cef_gpu_tests $<TARGET_FILE:msix_cef_ui_host>)
    set_tests_properties(runtime.ui.cef_gpu PROPERTIES TIMEOUT 600 LABELS ui)
endif()

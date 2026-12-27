cmake_minimum_required(VERSION 3.20)
project(BigBumpinRecomp)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Homebrew LLVM's libc++ no longer transitively includes <cstdlib> from
# headers that used to provide it; vendored fmt 11.0.2 relies on malloc/free
# being visible without including it directly. Force it in globally (C++
# only — cstdlib isn't a valid header for the C sources in this tree)
# rather than patching vendored third-party source.
add_compile_options(
    $<$<COMPILE_LANGUAGE:CXX>:-include>
    $<$<COMPILE_LANGUAGE:CXX>:cstdlib>
)

add_subdirectory(thirdparty/XenonRecomp)
add_subdirectory(tools)

enable_testing()
add_executable(XdvdfsLookupTest tests/xdvdfs_lookup_test.cpp host/xdvdfs.cpp)
add_test(NAME XdvdfsLookup COMMAND XdvdfsLookupTest
    "${CMAKE_CURRENT_SOURCE_DIR}/Big Bumpin' (USA).iso" "${CMAKE_CURRENT_SOURCE_DIR}/private/extracted")
set_tests_properties(XdvdfsLookup PROPERTIES SKIP_RETURN_CODE 77)

add_executable(GpuStateTest tests/gpu_state_test.cpp host/gpu_state.cpp)
add_test(NAME GpuState COMMAND GpuStateTest)

add_executable(GuestHeapTest tests/guest_heap_test.cpp)
add_test(NAME GuestHeap COMMAND GuestHeapTest)

add_executable(XenosTextureTest tests/xenos_texture_test.cpp host/xenos_texture.cpp)
add_test(NAME XenosTexture COMMAND XenosTextureTest)

add_executable(XenosShaderTest tests/xenos_shader_test.mm host/xenos_shader.cpp)
target_link_libraries(XenosShaderTest PRIVATE "-framework Metal" "-framework Foundation")
set_source_files_properties(tests/xenos_shader_test.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
add_test(NAME XenosShader COMMAND XenosShaderTest)
set_tests_properties(XenosShader PROPERTIES SKIP_RETURN_CODE 77)

add_executable(InputTest tests/input_test.mm host/input.mm)
target_link_libraries(InputTest PRIVATE "-framework AppKit" "-framework GameController")
set_source_files_properties(tests/input_test.mm host/input.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")
add_test(NAME Input COMMAND InputTest)

file(GLOB BIGBUMPIN_PPC_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/private/ppc/*.cpp")

if(BIGBUMPIN_PPC_SOURCES)
    add_library(BigBumpinPPC STATIC ${BIGBUMPIN_PPC_SOURCES})
    target_include_directories(BigBumpinPPC PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/private/ppc" "${CMAKE_CURRENT_SOURCE_DIR}/host")
    target_link_libraries(BigBumpinPPC PRIVATE XenonUtils)
    # Genuine, side-effect-free idle/wait loops in the real game code (e.g.
    # the top-level "spin forever once the main loop returns" fallback at
    # sub_825DEC18, Phase 3 Finding 126) are technically UB per the C++
    # standard's forward-progress rules, and clang's optimizer is allowed to
    # (and does, at -O3) replace a loop it proves never terminates and has
    # no observable side effects with a trap instruction instead of actually
    # looping. That's correct per the standard but wrong for recompiled
    # guest code: these loops are deliberate real-hardware idle states, not
    # unreachable code. -fno-finite-loops disables that specific assumption
    # for all of this generated PPC code.
    target_compile_options(BigBumpinPPC PRIVATE -Wno-unused-label -Wno-unused-variable -fno-finite-loops)

    add_executable(BigBumpinHost host/main.cpp host/kernel_stubs.cpp host/kernel_impl.cpp host/xdvdfs.cpp host/gpu_trace.cpp host/gpu_state.cpp host/xenos_shader.cpp host/xenos_texture.cpp host/gpu_renderer.mm host/renderer_metal.mm host/input.mm)
    target_link_libraries(BigBumpinHost PRIVATE BigBumpinPPC XenonUtils fmt::fmt "-framework Metal" "-framework MetalKit" "-framework Cocoa" "-framework QuartzCore" "-framework GameController")
    set_source_files_properties(host/gpu_renderer.mm host/renderer_metal.mm host/input.mm PROPERTIES COMPILE_FLAGS "-fobjc-arc")

    add_executable(PpcExtraOpsTest tests/ppc_extra_ops_test.cpp)
    target_include_directories(PpcExtraOpsTest PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/private/ppc" "${CMAKE_CURRENT_SOURCE_DIR}/host")
    target_link_libraries(PpcExtraOpsTest PRIVATE XenonUtils)
    add_test(NAME PpcExtraOps COMMAND PpcExtraOpsTest)
endif()

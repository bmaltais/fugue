# fugue-helper: Fugue's stable-diffusion.cpp (the `fugue` branch of github.com/bmaltais/stable-diffusion.cpp,
# upstream plus Fugue's changes as commits) at a pinned commit (spec 8.10).
# A project of its own, so the app's build and tests never compile the inference engine:
#
#   cmake -S helper -B build-helper -DFUGUE_HELPER_BACKEND=cuda   # or vulkan, cpu
#   cmake --build build-helper
#
# The pin moves only on purpose (spec 8.10): change the three commits and their hashes together,
# take the submodule commits from `git ls-tree <commit> ggml thirdparty/cutlass` of
# stable-diffusion.cpp (README.md). CI checks that packaging/PKGBUILD names the same commits.
# A packager that downloads the sources itself passes FETCHCONTENT_SOURCE_DIR_SDCPP,
# FETCHCONTENT_SOURCE_DIR_SDCPP_GGML and FETCHCONTENT_SOURCE_DIR_SDCPP_CUTLASS; so does
# bin/build-helper with FUGUE_SDCPP_SOURCE=<a local clone of the fork> (a developer's engine edits).
cmake_minimum_required(VERSION 3.25)
project(fugue_helper LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(FUGUE_HELPER_BACKEND "cpu" CACHE STRING "GPU backend of the helper: cuda, vulkan or cpu")
set_property(CACHE FUGUE_HELPER_BACKEND PROPERTY STRINGS cuda vulkan cpu)
if(NOT FUGUE_HELPER_BACKEND MATCHES "^(cuda|vulkan|cpu)$")
  message(FATAL_ERROR "FUGUE_HELPER_BACKEND must be cuda, vulkan or cpu, not '${FUGUE_HELPER_BACKEND}'")
endif()

# A commit on the fork's `fugue` branch (upstream 1f84309 merged in, plus Fugue's commits).
set(sdcpp_commit 4c57e6879db86937796d83f57ee33e3a17e08aef)
set(sdcpp_sha256 0c286ea453f43663b4494e64e6770daf787c9e63231c9bedcd9b31b14103669a)
set(ggml_commit 5db9ef67837ac4595b7d1470ef8070bf6c69b0f3)
set(ggml_sha256 9b750f9b93c1ff1e56f5d0d02a96d6800f8508601e53404b30d16f99e1b0f9f2)
set(cutlass_commit ad7b2f5e84fcfa124cb02b91d5bd26d238c0459e)
set(cutlass_sha256 36429479df2ab1cd1c7981c2d34e786106326ccfefc8846f902f76151a65e112)

# What `describe` reports of this build, so the app can tell whether the helper is the engine build it expects (spec 8.7). The app
# compiles in the same three commits (it reads them from this file); the version is the app's, read from its project() line when this
# folder sits in the app's tree. A developer's engine clone (bin/build-helper with FUGUE_SDCPP_SOURCE sets FUGUE_ENGINE_LOCAL) reports
# the fork as "local", which never matches.
set(FUGUE_ENGINE_LOCAL OFF CACHE BOOL "The engine is a local clone, not the pinned commit")
set(FUGUE_VERSION_SUFFIX "" CACHE STRING "Pre-release part of the version, from the tag")
set(helper_version "unknown")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../CMakeLists.txt")
  file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../CMakeLists.txt" app_project REGEX "^project\\(fugue VERSION [0-9.]+" LIMIT_COUNT 1)
  if(app_project MATCHES "VERSION ([0-9.]+)")
    set(helper_version "${CMAKE_MATCH_1}${FUGUE_VERSION_SUFFIX}")
  endif()
endif()
# A clone given as the engine's source (a .git folder: a developer's) is "local" too, whoever passed it; a packager's unpacked tarball has none.
if(FETCHCONTENT_SOURCE_DIR_SDCPP AND EXISTS "${FETCHCONTENT_SOURCE_DIR_SDCPP}/.git")
  set(FUGUE_ENGINE_LOCAL ON)
endif()
if(FUGUE_ENGINE_LOCAL)
  set(build_fork "local")
else()
  set(build_fork "${sdcpp_commit}")
endif()
if(FUGUE_HELPER_BACKEND STREQUAL "cuda")
  set(build_cutlass "${cutlass_commit}")
else()
  set(build_cutlass "")
endif()

include(FetchContent)
# Fetched only: stable-diffusion.cpp adds ggml from this path, after setting the backend options
# (adding it here would build a CPU-only ggml first).
FetchContent_Declare(sdcpp_ggml
  URL https://github.com/leejet/ggml/archive/${ggml_commit}.tar.gz
  URL_HASH SHA256=${ggml_sha256}
  SOURCE_SUBDIR none)
FetchContent_MakeAvailable(sdcpp_ggml)
FetchContent_GetProperties(sdcpp_ggml SOURCE_DIR ggml_dir)
set(SD_GGML_SOURCE_DIR "${ggml_dir}" CACHE PATH "" FORCE)

if(FUGUE_HELPER_BACKEND STREQUAL "cuda")
  FetchContent_Declare(sdcpp_cutlass
    URL https://github.com/NVIDIA/cutlass/archive/${cutlass_commit}.tar.gz
    URL_HASH SHA256=${cutlass_sha256}
    SOURCE_SUBDIR none)  # headers only: nothing to add
  FetchContent_MakeAvailable(sdcpp_cutlass)
  FetchContent_GetProperties(sdcpp_cutlass SOURCE_DIR cutlass_dir)
  set(SD_CUDA_CUTLASS_PATH "${cutlass_dir}" CACHE PATH "" FORCE)
  set(SD_CUDA ON CACHE BOOL "" FORCE)
elseif(FUGUE_HELPER_BACKEND STREQUAL "vulkan")
  set(SD_VULKAN ON CACHE BOOL "" FORCE)
endif()

# A package runs on other machines than the one that built it.
set(GGML_NATIVE OFF CACHE BOOL "")
set(SD_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SD_WEBP OFF CACHE BOOL "" FORCE)
set(SD_WEBM OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)

# Fixed source path: ccache then hits for every file an engine change did not touch, also across
# a pin move (an unpacked source in a new folder would recompile everything).
FetchContent_Declare(sdcpp
  URL https://github.com/bmaltais/stable-diffusion.cpp/archive/${sdcpp_commit}.tar.gz
  URL_HASH SHA256=${sdcpp_sha256}
  SOURCE_DIR ${FETCHCONTENT_BASE_DIR}/sdcpp-src
  SYSTEM)  # its headers (and thirdparty/: json.hpp, stb) warn under our flags; they are not ours
FetchContent_MakeAvailable(sdcpp)

# BERT's vocabulary (image.find's tokenizer) compiled in: a raw string in a generated source, so a host needs no file beside the binary.
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/src/data/bert-base-uncased-vocab.txt FUGUE_BERT_VOCAB)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/data/bert-base-uncased-vocab.txt)
configure_file(src/data/bert_vocab_data.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/bert_vocab_data.cpp @ONLY)

add_executable(fugue-helper src/main.cpp src/ops/registry.cpp src/ops/reconstruct.cpp src/ops/removebg.cpp src/ops/segment.cpp src/ops/find.cpp src/ops/removeobject.cpp src/ops/depth.cpp src/ops/object3d.cpp src/ops/op.h src/ops/onnx_support.h src/ops/segment.h src/model_pick.h src/job_refs.h src/restore.h src/reconstruct.h src/object3d.h src/birefnet.h src/sam.h src/sam_run.h src/sam_zip.h src/dino.h src/dino_run.h src/wordpiece.h src/wordpiece_tables.h src/bert_vocab.h src/lama.h src/lama_run.h src/depth.h src/onnx_image.h src/onnx_file.h src/pil_resize.h src/fetch.h src/sha256.h src/upload.h src/http_gate.h src/tls_trust.h)
target_link_libraries(fugue-helper PRIVATE stable-diffusion)
# TLS for `fetch` (src/fetch.h, spec 8.7): the helper's own client (src/http_get.h) over OpenSSL, certificates
# verified against the system's store (src/tls_trust.h). Without OpenSSL the helper still builds and serves, and says in `describe` that
# it fetches nothing (a package should depend on openssl). FUGUE_HELPER_STATIC_OPENSSL links libssl.a and libcrypto.a instead (the
# portable tarballs, bin/package-helper: one binary for hosts with OpenSSL 3, 4 or none); tls_trust.h then finds the host's CA bundle
# itself and reads no openssl.cnf. The Arch package links the system's OpenSSL.
option(FUGUE_HELPER_STATIC_OPENSSL "Link OpenSSL statically (the portable tarballs)" OFF)
add_library(fugue_helper_tls INTERFACE)
if(FUGUE_HELPER_STATIC_OPENSSL)
  set(OPENSSL_USE_STATIC_LIBS TRUE)
  find_package(OpenSSL 3 REQUIRED)
  target_compile_definitions(fugue_helper_tls INTERFACE FUGUE_HELPER_STATIC_OPENSSL)
else()
  find_package(OpenSSL)
endif()
if(OpenSSL_FOUND)
  target_compile_definitions(fugue_helper_tls INTERFACE CPPHTTPLIB_OPENSSL_SUPPORT)
  target_link_libraries(fugue_helper_tls INTERFACE OpenSSL::SSL OpenSSL::Crypto)
else()
  message(WARNING "OpenSSL not found: this fugue-helper cannot fetch models by source (--cache)")
endif()
target_link_libraries(fugue-helper PRIVATE fugue_helper_tls)
# ONNX Runtime for image.reconstruct (VGGT, src/reconstruct.h), image.removebg (BiRefNet, src/birefnet.h), image.segment (SAM 2.1, src/sam.h) and image.object3d (TripoSplat, src/object3d.h): optional, and only its
# headers are needed to build. The helper opens libonnxruntime.so.1 itself on first use (dlopen; ORT_API_MANUAL_INIT), so the same binary
# starts on a host without it and simply does not offer the capabilities; a package lists onnxruntime as an optional dependency. The library must be at least the headers' version
# (ORT_API_VERSION). ON (the default) uses the headers when they are found; OFF leaves the operation out.
option(FUGUE_HELPER_ONNXRUNTIME "image.reconstruct and image.object3d through ONNX Runtime, opened at run time" ON)
if(FUGUE_HELPER_ONNXRUNTIME)
  find_path(FUGUE_ONNXRUNTIME_INCLUDE onnxruntime_cxx_api.h PATH_SUFFIXES onnxruntime onnxruntime/core/session)
  if(FUGUE_ONNXRUNTIME_INCLUDE)
    target_include_directories(fugue-helper SYSTEM PRIVATE ${FUGUE_ONNXRUNTIME_INCLUDE})
    target_compile_definitions(fugue-helper PRIVATE FUGUE_HELPER_ONNX ORT_API_MANUAL_INIT)
    target_link_libraries(fugue-helper PRIVATE ${CMAKE_DL_LIBS})
    # image.object3d writes its splat with the engine's own writer (spec 14.7; plain C++17).
    target_sources(fugue-helper PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/engine/splat_file.cpp ${CMAKE_CURRENT_BINARY_DIR}/bert_vocab_data.cpp)
    target_include_directories(fugue-helper PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src)
    message(STATUS "fugue-helper: image.reconstruct and image.object3d, with ONNX Runtime's headers in ${FUGUE_ONNXRUNTIME_INCLUDE}")
  else()
    message(STATUS "fugue-helper: no ONNX Runtime headers, so no image.reconstruct or image.object3d")
  endif()
endif()
# cpp-httplib (--serve-http) is in stable-diffusion.cpp's thirdparty/ too.
target_include_directories(fugue-helper SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_compile_definitions(fugue-helper PRIVATE FUGUE_BACKEND="${FUGUE_HELPER_BACKEND}" FUGUE_HELPER_VERSION="${helper_version}"
  FUGUE_BUILD_FORK="${build_fork}" FUGUE_BUILD_GGML="${ggml_commit}" FUGUE_BUILD_CUTLASS="${build_cutlass}")
target_compile_options(fugue-helper PRIVATE -Wall -Wextra)
set_target_properties(fugue-helper PROPERTIES OUTPUT_NAME fugue-helper-${FUGUE_HELPER_BACKEND})
# The app looks for its helpers in lib/fugue (#78 picks one). Install with
# `--component fugue-helper`: stable-diffusion.cpp and ggml have install rules of their own.
install(TARGETS fugue-helper RUNTIME DESTINATION lib/fugue COMPONENT fugue-helper)

# The restore op's program against the engine's checker (no model, no GPU): not built by default.
enable_testing()
add_executable(fugue-helper-restore-test EXCLUDE_FROM_ALL test/restore_test.cpp)
target_link_libraries(fugue-helper-restore-test PRIVATE stable-diffusion)
target_include_directories(fugue-helper-restore-test PRIVATE src)
target_compile_options(fugue-helper-restore-test PRIVATE -Wall -Wextra)
add_test(NAME restore-program COMMAND fugue-helper-restore-test)

# The fetch operation against a server on loopback (no engine, no network): not built by default.
find_package(Threads REQUIRED)
add_executable(fugue-helper-fetch-test EXCLUDE_FROM_ALL test/fetch_test.cpp src/fetch.h src/sha256.h)
target_include_directories(fugue-helper-fetch-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-fetch-test PRIVATE src)
target_link_libraries(fugue-helper-fetch-test PRIVATE Threads::Threads)
target_link_libraries(fugue-helper-fetch-test PRIVATE fugue_helper_tls)
target_compile_options(fugue-helper-fetch-test PRIVATE -Wall -Wextra)
add_test(NAME fetch COMMAND fugue-helper-fetch-test)

# The options for a session someone else starts (src/serve_flags.h): stdin EOF, idle exit, the Unix socket, no shared port. No engine: not built
# by default.
add_executable(fugue-helper-serve-flags-test EXCLUDE_FROM_ALL test/serve_flags_test.cpp src/serve_flags.h)
target_include_directories(fugue-helper-serve-flags-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-serve-flags-test PRIVATE src)
target_link_libraries(fugue-helper-serve-flags-test PRIVATE Threads::Threads)
target_link_libraries(fugue-helper-serve-flags-test PRIVATE fugue_helper_tls)
target_compile_options(fugue-helper-serve-flags-test PRIVATE -Wall -Wextra)
add_test(NAME serve-flags COMMAND fugue-helper-serve-flags-test)
# ... and the real binary (it must be built: the default target): its usage, a failed bind, the socket removed when stdin closes.
add_test(NAME serve-flags-binary COMMAND sh ${CMAKE_CURRENT_SOURCE_DIR}/test/flags_smoke.sh $<TARGET_FILE:fugue-helper>)

# The chunked upload (src/upload.h) behind the helper's door (src/http_gate.h), on loopback: no engine.
add_executable(fugue-helper-upload-test EXCLUDE_FROM_ALL test/upload_test.cpp src/upload.h src/model_upload.h src/fetch.h src/http_gate.h src/serve_flags.h src/sha256.h)
target_include_directories(fugue-helper-upload-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-upload-test PRIVATE src)
target_link_libraries(fugue-helper-upload-test PRIVATE Threads::Threads)
target_link_libraries(fugue-helper-upload-test PRIVATE fugue_helper_tls)
target_compile_options(fugue-helper-upload-test PRIVATE -Wall -Wextra)
add_test(NAME upload COMMAND fugue-helper-upload-test)

# The plain media files (src/media_file.h): a YUV4MPEG2 clip and a WAV, written and read back. No engine: not built by default.
add_executable(fugue-helper-media-file-test EXCLUDE_FROM_ALL test/media_file_test.cpp src/media_file.h)
target_include_directories(fugue-helper-media-file-test PRIVATE src)
target_compile_options(fugue-helper-media-file-test PRIVATE -Wall -Wextra)
add_test(NAME media-file COMMAND fugue-helper-media-file-test)

# The rules of linked jobs (src/job_refs.h): which input names another job's output, what a consumer reads or fails with, and which jobs wait
# on which. No engine, no network: not built by default.
add_executable(fugue-helper-job-refs-test EXCLUDE_FROM_ALL test/job_refs_test.cpp src/job_refs.h)
target_include_directories(fugue-helper-job-refs-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-job-refs-test PRIVATE src)
target_compile_options(fugue-helper-job-refs-test PRIVATE -Wall -Wextra)
add_test(NAME job-refs COMMAND fugue-helper-job-refs-test)

# image.reconstruct's pure parts (src/reconstruct.h): the preprocessing against Pillow's bytes, the camera, the points, the PLY and the
# .onnx check. No ONNX Runtime, no model: not built by default.
add_executable(fugue-helper-reconstruct-test EXCLUDE_FROM_ALL test/reconstruct_test.cpp src/reconstruct.h src/onnx_stage.h)
target_include_directories(fugue-helper-reconstruct-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-reconstruct-test PRIVATE src)
target_compile_options(fugue-helper-reconstruct-test PRIVATE -Wall -Wextra)
add_test(NAME reconstruct COMMAND fugue-helper-reconstruct-test)

# image.object3d's pure parts (src/object3d.h): the preprocessing against Pillow's bytes, the sampler's schedule and
# steps, the octree, the splat and its camera, the .onnx checks. No ONNX Runtime, no model: not built by default.
add_executable(fugue-helper-object3d-test EXCLUDE_FROM_ALL test/object3d_test.cpp src/object3d.h
  ${CMAKE_CURRENT_SOURCE_DIR}/../src/engine/splat_file.cpp)
target_include_directories(fugue-helper-object3d-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-object3d-test PRIVATE src ${CMAKE_CURRENT_SOURCE_DIR}/../src)
target_compile_options(fugue-helper-object3d-test PRIVATE -Wall -Wextra)
add_test(NAME object3d COMMAND fugue-helper-object3d-test)

# image.removebg's pure parts (src/birefnet.h): Pillow's bilinear resize, BiRefNet's input and mask against the Remove Background pack's
# Python, the .onnx check. No ONNX Runtime, no model: not built by default.
add_executable(fugue-helper-birefnet-test EXCLUDE_FROM_ALL test/birefnet_test.cpp src/birefnet.h src/pil_resize.h)
target_include_directories(fugue-helper-birefnet-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-birefnet-test PRIVATE src)
target_compile_options(fugue-helper-birefnet-test PRIVATE -Wall -Wextra)
add_test(NAME birefnet COMMAND fugue-helper-birefnet-test)

# image.segment's pure parts (src/sam.h) and the bundle's unpacking (src/sam_zip.h): prompts, the choice among the masks and the mask against the
# Segment pack's Python, the graph checks, the embeddings' cache, archives made with the zip library the engine vendors (thirdparty/zip.c, miniz,
# which the helper links through the engine). No ONNX Runtime, no model: not built by default.
add_executable(fugue-helper-sam-test EXCLUDE_FROM_ALL test/sam_test.cpp src/sam.h src/sam_zip.h src/birefnet.h src/pil_resize.h ${sdcpp_SOURCE_DIR}/thirdparty/zip.c)
set_source_files_properties(${sdcpp_SOURCE_DIR}/thirdparty/zip.c PROPERTIES COMPILE_OPTIONS "-w") # the vendored C file's warnings are not ours
target_include_directories(fugue-helper-sam-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-sam-test PRIVATE src)
target_compile_options(fugue-helper-sam-test PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
add_test(NAME sam COMMAND fugue-helper-sam-test)

# image.find's pure parts (src/dino.h) and its tokenizer (src/wordpiece.h, with the vocabulary the helper embeds): the query, the text ids, the
# picture's input and the decoding of the boxes against the Find by Text pack's Python. No ONNX Runtime, no model: not built by default.
add_executable(fugue-helper-dino-test EXCLUDE_FROM_ALL test/dino_test.cpp src/dino.h src/wordpiece.h src/wordpiece_tables.h src/pil_resize.h
  ${CMAKE_CURRENT_BINARY_DIR}/bert_vocab_data.cpp)
target_include_directories(fugue-helper-dino-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-dino-test PRIVATE src)
target_compile_definitions(fugue-helper-dino-test PRIVATE FUGUE_DINO_VOCAB_FILE="${CMAKE_CURRENT_SOURCE_DIR}/src/data/bert-base-uncased-vocab.txt")
target_compile_options(fugue-helper-dino-test PRIVATE -Wall -Wextra)
add_test(NAME dino COMMAND fugue-helper-dino-test)

# image.removeobject's pure parts (src/lama.h) and image.depth's (src/depth.h): the model's inputs, the result laid over the picture, the size the picture is
# looked at and the depth picture against the LaMa Fill and Depth packs' Python (test/lama_depth_reference.h, made by test/gen_lama_depth_reference.py), the
# .onnx checks. No ONNX Runtime, no model: not built by default.
add_executable(fugue-helper-lama-test EXCLUDE_FROM_ALL test/lama_test.cpp src/lama.h src/pil_resize.h test/lama_depth_reference.h)
target_include_directories(fugue-helper-lama-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-lama-test PRIVATE src test)
target_compile_options(fugue-helper-lama-test PRIVATE -Wall -Wextra)
add_test(NAME lama COMMAND fugue-helper-lama-test)
# Where the helper finds ONNX Runtime, the order the CUDA libraries beside it open in, and the plain sentence for a CUDA that cannot start
# (src/onnx_libraries.h). Pure: not built by default.
add_executable(fugue-helper-onnx-libraries-test EXCLUDE_FROM_ALL test/onnx_libraries_test.cpp src/onnx_libraries.h)
target_include_directories(fugue-helper-onnx-libraries-test PRIVATE src)
target_compile_options(fugue-helper-onnx-libraries-test PRIVATE -Wall -Wextra)
add_test(NAME onnx-libraries COMMAND fugue-helper-onnx-libraries-test)
add_executable(fugue-helper-depth-test EXCLUDE_FROM_ALL test/depth_test.cpp src/depth.h src/birefnet.h src/pil_resize.h test/lama_depth_reference.h)
target_include_directories(fugue-helper-depth-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty)
target_include_directories(fugue-helper-depth-test PRIVATE src test)
target_compile_options(fugue-helper-depth-test PRIVATE -Wall -Wextra)
add_test(NAME depth COMMAND fugue-helper-depth-test)

# One CPU run of ONNX Runtime on a tiny stand-in graph through the code the op uses (src/onnx_image.h, birefnet.h). It links the library
# (the helper itself opens it at run time), so it exists only where the headers and the library are found; without them it is not
# defined, which is its skip. Not built by default.
find_library(FUGUE_ONNXRUNTIME_LIBRARY onnxruntime)
if(FUGUE_ONNXRUNTIME_INCLUDE AND FUGUE_ONNXRUNTIME_LIBRARY)
  add_executable(fugue-helper-onnx-image-test EXCLUDE_FROM_ALL test/onnx_image_test.cpp src/onnx_image.h src/birefnet.h)
  target_include_directories(fugue-helper-onnx-image-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty ${FUGUE_ONNXRUNTIME_INCLUDE})
  target_include_directories(fugue-helper-onnx-image-test PRIVATE src)
  target_link_libraries(fugue-helper-onnx-image-test PRIVATE ${FUGUE_ONNXRUNTIME_LIBRARY})
  target_compile_options(fugue-helper-onnx-image-test PRIVATE -Wall -Wextra)
  add_test(NAME onnx-image COMMAND fugue-helper-onnx-image-test ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/tiny-birefnet.onnx)
  # image.find's run (src/dino_run.h) on the pack's stand-in GroundingDINO graph (test/fixtures/tiny-dino.onnx, made by its tests/make_dino_fixture.py).
  add_executable(fugue-helper-onnx-dino-test EXCLUDE_FROM_ALL test/onnx_dino_test.cpp src/dino.h src/dino_run.h src/wordpiece.h src/wordpiece_tables.h
    src/pil_resize.h ${CMAKE_CURRENT_BINARY_DIR}/bert_vocab_data.cpp)
  target_include_directories(fugue-helper-onnx-dino-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty ${FUGUE_ONNXRUNTIME_INCLUDE})
  target_include_directories(fugue-helper-onnx-dino-test PRIVATE src)
  target_link_libraries(fugue-helper-onnx-dino-test PRIVATE ${FUGUE_ONNXRUNTIME_LIBRARY})
  target_compile_options(fugue-helper-onnx-dino-test PRIVATE -Wall -Wextra)
  add_test(NAME onnx-dino COMMAND fugue-helper-onnx-dino-test ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/tiny-dino.onnx)
  # image.removeobject's and image.depth's runs (src/lama_run.h, onnx_image.h) on the packs' stand-in graphs (test/fixtures/tiny-lama.onnx and tiny-depth.onnx).
  add_executable(fugue-helper-onnx-lama-depth-test EXCLUDE_FROM_ALL test/onnx_lama_depth_test.cpp src/lama.h src/lama_run.h src/depth.h src/birefnet.h
    src/onnx_image.h src/pil_resize.h)
  target_include_directories(fugue-helper-onnx-lama-depth-test SYSTEM PRIVATE ${sdcpp_SOURCE_DIR}/thirdparty ${FUGUE_ONNXRUNTIME_INCLUDE})
  target_include_directories(fugue-helper-onnx-lama-depth-test PRIVATE src)
  target_link_libraries(fugue-helper-onnx-lama-depth-test PRIVATE ${FUGUE_ONNXRUNTIME_LIBRARY})
  target_compile_options(fugue-helper-onnx-lama-depth-test PRIVATE -Wall -Wextra)
  add_test(NAME onnx-lama-depth COMMAND fugue-helper-onnx-lama-depth-test ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/tiny-lama.onnx ${CMAKE_CURRENT_SOURCE_DIR}/test/fixtures/tiny-depth.onnx)
else()
  message(STATUS "fugue-helper: no ONNX Runtime library or headers here, so no onnx-image test")
endif()

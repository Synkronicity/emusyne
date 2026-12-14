# The product a build makes from its cores (EmusyneCores.cmake): its name, id and version. The id
# names the executables and the settings directory and ini, so products never share settings. Every
# product also reports the engine it was built from: emusyne-lib's version and the commit (stamped at
# build time by EmusyneCommit.cmake), so two products of the same engine say so.

# The version of emusyne-lib and its cores, and of the product built from them. A release build is given its tag's
# (release.yml passes -DEMUSYNE_VERSION=0.1.7 for the tag v0.1.7); any other build takes the newest v* tag its commit
# has, and a checkout without git the version written here.
set(EMUSYNE_VERSION "" CACHE STRING "Version (default: the newest v* tag of the commit)")
if(NOT EMUSYNE_VERSION STREQUAL "")
    set(EMUSYNE_ENGINE_VERSION "${EMUSYNE_VERSION}")
else()
    execute_process(
        COMMAND git -C "${CMAKE_SOURCE_DIR}" describe --tags --match "v[0-9]*" --abbrev=0
        OUTPUT_VARIABLE _emusyne_tag OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET RESULT_VARIABLE _emusyne_tag_failed)
    if(NOT _emusyne_tag_failed AND _emusyne_tag MATCHES "^v([0-9]+\\.[0-9]+\\.[0-9]+(\\.[0-9]+)?)$")
        set(EMUSYNE_ENGINE_VERSION "${CMAKE_MATCH_1}")
    else()
        set(EMUSYNE_ENGINE_VERSION 0.1.10.1)
    endif()
endif()

set(EMUSYNE_PRODUCT_NAME "Emusyne" CACHE STRING "Product name: title bar, About and --version")
set(EMUSYNE_PRODUCT_ID "emusyne-emu" CACHE STRING
    "Product id: executable name and settings directory and ini (letters, digits, '.', '_' and '-')")
# The product's version is the engine's. (It was a cached setting once: a build directory kept the version it was
# first configured with.)
unset(EMUSYNE_PRODUCT_VERSION CACHE)
set(EMUSYNE_PRODUCT_VERSION "${EMUSYNE_ENGINE_VERSION}")

if(NOT EMUSYNE_PRODUCT_ID MATCHES "^[A-Za-z0-9._-]+$")
    message(FATAL_ERROR "EMUSYNE_PRODUCT_ID '${EMUSYNE_PRODUCT_ID}' is not a valid file name")
endif()
foreach(text IN ITEMS EMUSYNE_PRODUCT_NAME EMUSYNE_PRODUCT_VERSION)
    if("${${text}}" MATCHES "[\"\\\\]")
        message(FATAL_ERROR "${text} may not contain quotes or backslashes")
    endif()
endforeach()
# The default product keeps its historic executable names; another one is named by its id.
if(EMUSYNE_PRODUCT_ID STREQUAL "emusyne-emu")
    set(EMUSYNE_PRODUCT_DEFAULT TRUE)
else()
    set(EMUSYNE_PRODUCT_DEFAULT FALSE)
endif()
message(STATUS "emusyne: product ${EMUSYNE_PRODUCT_NAME} ${EMUSYNE_PRODUCT_VERSION} (${EMUSYNE_PRODUCT_ID}), engine ${EMUSYNE_ENGINE_VERSION}")

string(APPEND _emusyne_config "\n#define EMUSYNE_PRODUCT_NAME \"${EMUSYNE_PRODUCT_NAME}\"\n")
string(APPEND _emusyne_config "#define EMUSYNE_PRODUCT_ID \"${EMUSYNE_PRODUCT_ID}\"\n")
string(APPEND _emusyne_config "#define EMUSYNE_PRODUCT_VERSION \"${EMUSYNE_PRODUCT_VERSION}\"\n")
string(APPEND _emusyne_config "#define EMUSYNE_ENGINE_VERSION \"${EMUSYNE_ENGINE_VERSION}\"\n")
list(JOIN EMUSYNE_SELECTED_CORES " " _emusyne_cores_list)
string(APPEND _emusyne_config "#define EMUSYNE_BUILT_CORES \"${_emusyne_cores_list}\"\n")

set(EMUSYNE_GENERATED_DIR "${CMAKE_BINARY_DIR}/generated")
file(CONFIGURE OUTPUT "${EMUSYNE_GENERATED_DIR}/emusyne_build_config.h" CONTENT "${_emusyne_config}" @ONLY)

# The product a build makes from its cores (EmusyneCores.cmake): its name, id and version. The id
# names the executables and the settings directory and ini, so products never share settings. Every
# product also reports the engine it was built from: emusyne-lib's version and the commit (stamped at
# build time by EmusyneCommit.cmake), so two products of the same engine say so.

set(EMUSYNE_ENGINE_VERSION 0.1.0) # emusyne-lib and its cores

set(EMUSYNE_PRODUCT_NAME "Emusyne" CACHE STRING "Product name: title bar, About and --version")
set(EMUSYNE_PRODUCT_ID "emusyne-emu" CACHE STRING
    "Product id: executable name and settings directory and ini (letters, digits, '.', '_' and '-')")
set(EMUSYNE_PRODUCT_VERSION "${EMUSYNE_ENGINE_VERSION}" CACHE STRING "Product version")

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

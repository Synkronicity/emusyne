# EMUSYNE_LINUX_DIST: fails when FILE needs a glibc newer than FLOOR (the GLIBC_x.y versions its dynamic
# symbols ask for), naming the symbols. A newer build machine's glibc, or a function it versioned anew,
# then breaks the build rather than the systems the executable is for (helpers/glibc_compat.cpp).
execute_process(COMMAND ${OBJDUMP} -T ${FILE} OUTPUT_VARIABLE dump RESULT_VARIABLE status)
if(NOT status EQUAL 0)
    message(FATAL_ERROR "glibc floor: ${OBJDUMP} -T ${FILE} failed")
endif()
string(REGEX MATCHALL "GLIBC_[0-9]+\\.[0-9]+[^\n]*" lines "${dump}")
set(over "")
foreach(line IN LISTS lines)
    string(REGEX MATCH "GLIBC_([0-9]+\\.[0-9]+)" version "${line}")
    set(version "${CMAKE_MATCH_1}") # the REPLACE below sets CMAKE_MATCH_1 again
    if(version VERSION_GREATER FLOOR)
        string(REGEX REPLACE ".*[ \t]" "" name "${line}")
        list(APPEND over "${name}@GLIBC_${version}")
    endif()
endforeach()
if(over)
    list(REMOVE_DUPLICATES over)
    message(FATAL_ERROR "${FILE} needs a glibc newer than ${FLOOR}: ${over} (helpers/glibc_compat.cpp)")
endif()

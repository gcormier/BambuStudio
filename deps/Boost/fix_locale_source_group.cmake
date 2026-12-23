# Run from the Boost source directory as part of the patch step.
# Boost.Locale 1.84 calls source_group(TREE ...) with a file list that newer
# CMake releases (4.5) reject ("is not a prefix of file"), which aborts the
# configure step. The calls only affect IDE folder layout, so drop them.
set(_file "libs/locale/CMakeLists.txt")
if (EXISTS "${_file}")
    file(READ "${_file}" _content)
    string(REGEX REPLACE "(^|\n)source_group\\(TREE [^\n]*" "\\1" _patched "${_content}")
    if (NOT _patched STREQUAL _content)
        file(WRITE "${_file}" "${_patched}")
        message(STATUS "Boost.Locale: removed source_group(TREE ...) calls")
    endif ()
endif ()

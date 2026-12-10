# kVersion in src/version.h is the project's one version, the one the build
# reads; a release also writes it by hand into three files, and this check
# (the version_sync ctest test, label docs) fails when any of them differs,
# so a release's bump commit cannot leave one behind:
#   - the C++ page's FetchContent snippet: every `GIT_TAG` line names
#     `v<kVersion>`;
#   - CITATION.cff: the top-level `version:` (quoted or not) is `<kVersion>`;
#   - the README's @software BibTeX entry: its `version = {...}` is
#     `<kVersion>`.
#
# Usage: cmake -DVERSION_HEADER=<src/version.h> -DDOC=<docs/cpp.md>
#              -DCITATION=<CITATION.cff> -DREADME=<README.md>
#              -P version_sync.cmake

foreach(file IN ITEMS "${VERSION_HEADER}" "${DOC}" "${CITATION}" "${README}")
    if(NOT EXISTS "${file}")
        message(FATAL_ERROR "${file} is missing")
    endif()
endforeach()

# Read whole: file(STRINGS) would split the C++ line at its `;`.
file(READ "${VERSION_HEADER}" header)
if(NOT header MATCHES "kVersion = \"([0-9]+\\.[0-9]+\\.[0-9]+)\"")
    message(FATAL_ERROR "No kVersion in ${VERSION_HEADER}")
endif()
set(version "${CMAKE_MATCH_1}")
set(expected "v${version}")

# docs/cpp.md: every GIT_TAG pins the release tag.
file(STRINGS "${DOC}" tag_lines REGEX "GIT_TAG")
if(NOT tag_lines)
    message(FATAL_ERROR "${DOC} has no GIT_TAG line: its FetchContent snippet "
        "must pin ${expected}")
endif()
foreach(line IN LISTS tag_lines)
    if(NOT line MATCHES "GIT_TAG[ \t]+([^ \t)]+)")
        message(FATAL_ERROR "${DOC}: a GIT_TAG without a value: '${line}'")
    endif()
    if(NOT CMAKE_MATCH_1 STREQUAL expected)
        message(FATAL_ERROR "${DOC} pins ${CMAKE_MATCH_1}, but the project "
            "version (kVersion in ${VERSION_HEADER}) is ${expected}: set the "
            "snippet's GIT_TAG to ${expected}")
    endif()
endforeach()

# CITATION.cff: one top-level `version:`, unquoted or quoted.
file(STRINGS "${CITATION}" citation_lines REGEX "^version:")
list(LENGTH citation_lines citation_count)
if(NOT citation_count EQUAL 1)
    message(FATAL_ERROR "${CITATION} has ${citation_count} top-level version: "
        "lines, not one: it must say version: ${version}")
endif()
if(citation_lines MATCHES "^version:[ \t]*([\"']?)([^\"' \t]*)([\"']?)[ \t]*$")
    set(open_quote "${CMAKE_MATCH_1}")
    set(cited "${CMAKE_MATCH_2}")
    set(close_quote "${CMAKE_MATCH_3}")
endif()
if(NOT DEFINED cited OR NOT "${open_quote}" STREQUAL "${close_quote}")
    message(FATAL_ERROR "${CITATION}: a version: that cannot be read: "
        "'${citation_lines}'")
endif()
if(NOT cited STREQUAL version)
    message(FATAL_ERROR "${CITATION} says version ${cited}, but the "
        "project version (kVersion in ${VERSION_HEADER}) is ${version}: set its "
        "version: to ${version} (and date-released to the release's date)")
endif()

# README.md: the @software entry's `version = {...}`, up to the entry's
# closing brace at the start of a line.
file(READ "${README}" readme)
string(FIND "${readme}" "@software{" entry_start)
if(entry_start EQUAL -1)
    message(FATAL_ERROR "${README} has no @software BibTeX entry: its citation "
        "must carry version = {${version}}")
endif()
string(SUBSTRING "${readme}" ${entry_start} -1 entry)
string(FIND "${entry}" "\n}" entry_end)
if(NOT entry_end EQUAL -1)
    string(SUBSTRING "${entry}" 0 ${entry_end} entry)
endif()
if(NOT entry MATCHES "[ \t,\n]version[ \t]*=[ \t]*[{\"]([^}\"]*)[}\"]")
    message(FATAL_ERROR "${README}'s @software BibTeX entry has no version "
        "field: add version = {${version}}")
endif()
if(NOT CMAKE_MATCH_1 STREQUAL version)
    message(FATAL_ERROR "${README}'s @software BibTeX entry says version "
        "${CMAKE_MATCH_1}, but the project version (kVersion in "
        "${VERSION_HEADER}) is ${version}: set it to version = {${version}}")
endif()

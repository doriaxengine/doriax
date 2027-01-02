# Brings DESTINATION up to date with SOURCE

string(REGEX REPLACE "([][*?])" "[\\1]" DESTINATION_GLOB "${DESTINATION}")
file(GLOB_RECURSE copied_paths LIST_DIRECTORIES true RELATIVE "${DESTINATION}" "${DESTINATION_GLOB}/*")
# a [ or ] alone in a name would join the paths of a list
string(REPLACE "[" "\n" copied_paths "${copied_paths}")
string(REPLACE "]" "\r" copied_paths "${copied_paths}")
foreach(copied_path IN LISTS copied_paths)
    string(REPLACE "\n" "[" copied_path "${copied_path}")
    string(REPLACE "\r" "]" copied_path "${copied_path}")
    # a file where there was a folder replaces it, and the other way too
    if(IS_DIRECTORY "${DESTINATION}/${copied_path}")
        if(IS_DIRECTORY "${SOURCE}/${copied_path}")
            continue()
        endif()
    elseif(EXISTS "${SOURCE}/${copied_path}" AND NOT IS_DIRECTORY "${SOURCE}/${copied_path}")
        continue()
    endif()
    file(REMOVE_RECURSE "${DESTINATION}/${copied_path}")
endforeach()

# gone since CMake ran
if(NOT EXISTS "${SOURCE}")
    return()
endif()

set(copy_command copy_directory)
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.26)
    set(copy_command copy_directory_if_different)
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" -E ${copy_command} "${SOURCE}" "${DESTINATION}" COMMAND_ERROR_IS_FATAL ANY)

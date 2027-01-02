# Writes STAMP again when the assets or scripts in SOURCE changed, for what packs them

string(REGEX REPLACE "([][*?])" "[\\1]" SOURCE_GLOB "${SOURCE}")
file(GLOB_RECURSE paths FOLLOW_SYMLINKS "${SOURCE_GLOB}/assets/*" "${SOURCE_GLOB}/lua/*")
# a [ or ] alone in a name would join the paths of a list
string(REPLACE "[" "\n" paths "${paths}")
string(REPLACE "]" "\r" paths "${paths}")
set(content)
foreach(path IN LISTS paths)
    string(REPLACE "\n" "[" path "${path}")
    string(REPLACE "\r" "]" path "${path}")
    file(TIMESTAMP "${path}" time "%s %f")
    string(APPEND content "${path} ${time}\n")
endforeach()
# a hash, as an @ in a name would be a variable
string(SHA1 content "${content}")
file(CONFIGURE OUTPUT "${STAMP}" CONTENT "${content}" @ONLY)

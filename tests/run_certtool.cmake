# End-to-end operator workflow with msix_certtool (the commands in docs/SECURITY.md):
# create a server certificate, sign a server list with its fingerprint, verify it,
# detect tampering, then remove the certificate.
# Inputs: TOOL, WORK_DIR
file(REMOVE_RECURSE "${WORK_DIR}")
file(MAKE_DIRECTORY "${WORK_DIR}")

# Never leave the test certificate in the user's store, even when a step fails.
function(cleanup_and_fail msg)
    if(DEFINED thumbprint AND NOT thumbprint STREQUAL "")
        execute_process(COMMAND "${TOOL}" remove --thumbprint ${thumbprint} OUTPUT_QUIET ERROR_QUIET)
    endif()
    message(FATAL_ERROR "${msg}")
endfunction()

function(tool out_var expect_success)
    execute_process(COMMAND "${TOOL}" ${ARGN} RESULT_VARIABLE rc OUTPUT_VARIABLE out ERROR_VARIABLE err)
    if(expect_success AND NOT rc EQUAL 0)
        cleanup_and_fail("msix_certtool ${ARGN} failed (${rc}):\n${out}\n${err}")
    elseif(NOT expect_success AND rc EQUAL 0)
        cleanup_and_fail("msix_certtool ${ARGN} unexpectedly succeeded:\n${out}")
    endif()
    message("${out}${err}")
    set(${out_var} "${out}${err}" PARENT_SCOPE)
endfunction()

tool(created TRUE create --subject CN=msix-certtool-test --days 2)
string(REGEX MATCH "thumbprint   ([0-9A-F]+)" _ "${created}")
set(thumbprint "${CMAKE_MATCH_1}")
string(REGEX MATCH "sha256       ([0-9a-f]+)" _ "${created}")
set(fingerprint "${CMAKE_MATCH_1}")
if(NOT thumbprint OR NOT fingerprint)
    message(FATAL_ERROR "could not parse create output")
endif()

tool(shown TRUE show --thumbprint ${thumbprint})
tool(_ TRUE keygen --private "${WORK_DIR}/discovery.key" --public "${WORK_DIR}/discovery.pub")
file(WRITE "${WORK_DIR}/servers.tsv" "# name\thost\tport\tfingerprints\nEU Central #1\t203.0.113.10\t27015\t${fingerprint}\n")
tool(_ TRUE sign --key "${WORK_DIR}/discovery.key" --servers "${WORK_DIR}/servers.tsv" --out "${WORK_DIR}/servers.signed" --valid-hours 1)
# 0.3.1: lifetimes above 24 h widen the revocation window and need --force (a flag
# without a value, which must not swallow the option after it).
tool(_ FALSE sign --key "${WORK_DIR}/discovery.key" --servers "${WORK_DIR}/servers.tsv" --out "${WORK_DIR}/long.signed" --valid-hours 48)
tool(_ FALSE sign --key "${WORK_DIR}/discovery.key" --servers "${WORK_DIR}/servers.tsv" --out "${WORK_DIR}/long.signed" --valid-hours 6x)
tool(_ TRUE sign --key "${WORK_DIR}/discovery.key" --servers "${WORK_DIR}/servers.tsv" --force --out "${WORK_DIR}/long.signed" --valid-hours 48)
if(NOT EXISTS "${WORK_DIR}/long.signed")
    cleanup_and_fail("--force swallowed --out")
endif()
tool(verified TRUE verify --key "${WORK_DIR}/discovery.pub" --list "${WORK_DIR}/servers.signed")
string(FIND "${verified}" "${fingerprint}" found)
if(found EQUAL -1)
    cleanup_and_fail("verified list does not contain the certificate fingerprint")
endif()

# CRLF conversion alone (git autocrlf, editors) must not break verification.
file(READ "${WORK_DIR}/servers.signed" text)
string(REPLACE "\r\n" "\n" lf "${text}")
file(WRITE "${WORK_DIR}/crlf.signed" "${lf}") # CMake on Windows writes '\n' as CRLF
file(READ "${WORK_DIR}/crlf.signed" check HEX)
string(FIND "${check}" "0d0a" has_crlf)
if(has_crlf EQUAL -1) # other platforms: convert explicitly
    string(REPLACE "\n" "\r\n" crlf "${lf}")
    file(WRITE "${WORK_DIR}/crlf.signed" "${crlf}")
endif()
file(READ "${WORK_DIR}/crlf.signed" check HEX)
string(FIND "${check}" "0d0d0a" doubled)
string(FIND "${check}" "0d0a" has_crlf)
if(has_crlf EQUAL -1 OR NOT doubled EQUAL -1)
    cleanup_and_fail("test setup: crlf.signed does not have clean CRLF line endings")
endif()
tool(_ TRUE verify --key "${WORK_DIR}/discovery.pub" --list "${WORK_DIR}/crlf.signed")

string(REPLACE "27015" "27016" text "${text}")
file(WRITE "${WORK_DIR}/tampered.signed" "${text}")
tool(rejected FALSE verify --key "${WORK_DIR}/discovery.pub" --list "${WORK_DIR}/tampered.signed")
string(FIND "${rejected}" "signature-invalid" is_sig)
if(is_sig EQUAL -1)
    cleanup_and_fail("tampered list was not rejected as signature-invalid")
endif()
tool(_ FALSE verify --key "${WORK_DIR}/discovery.key" --list "${WORK_DIR}/servers.signed")

tool(_ TRUE remove --thumbprint ${thumbprint})
tool(_ FALSE show --thumbprint ${thumbprint})

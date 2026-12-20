# FIXME: Send wake-all-pending-transfers.patch upstream. RequestServer needs it to use CURLOPT_PIPEWAIT, and goes without
#        when it is missing.
# FIXME: Send wait-for-http2-stream-limit.patch upstream. It keeps curl from opening more HTTP/2 streams before the server
#        tells its limit than strict servers like www.heise.de accept.
# NB: This is vcpkg's own curl port with three more patches. To update curl, update the version in vcpkg.json here.
set(ladybird_curl_patches "${CMAKE_CURRENT_LIST_DIR}/wake-all-pending-transfers.patch" "${CMAKE_CURRENT_LIST_DIR}/wait-for-http2-stream-limit.patch" "${CMAKE_CURRENT_LIST_DIR}/pass-through-unknown-content-codings.patch")
set(CURRENT_PORT_DIR "${VCPKG_ROOT_DIR}/ports/curl")

macro(vcpkg_from_github)
    _vcpkg_from_github(${ARGN} ${ladybird_curl_patches})
endmacro()

# Qt Network loads the system libproxy, which imports versioned OpenSSL curl symbols.
if(VCPKG_TARGET_IS_LINUX)
    list(APPEND VCPKG_CMAKE_CONFIGURE_OPTIONS -DCURL_LIBCURL_VERSIONED_SYMBOLS=ON)
endif()

include("${CURRENT_PORT_DIR}/portfile.cmake")

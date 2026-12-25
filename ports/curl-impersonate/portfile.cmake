vcpkg_minimum_required(VERSION 2022-10-12)

set(CURL_IMPERSONATE_VERSION 2.5.0)

if(VCPKG_TARGET_IS_WINDOWS)
  set(CURL_IMPERSONATE_ARCHIVE
      "https://github.com/lexiforest/curl-impersonate/releases/download/v${CURL_IMPERSONATE_VERSION}/libcurl-impersonate-v${CURL_IMPERSONATE_VERSION}.x86_64-win32.tar.gz")
  set(CURL_IMPERSONATE_SHA512
      "1FD209373827358D780D3436541D91C6B4E03CD3BB337731235C4E157B3EDFFADA5C264C1446DCBDA323DC5B2D8454F61ADC736E9090A227DB49D2C838FFAE8D")
elseif(VCPKG_TARGET_IS_LINUX)
  set(CURL_IMPERSONATE_ARCHIVE
      "https://github.com/lexiforest/curl-impersonate/releases/download/v${CURL_IMPERSONATE_VERSION}/libcurl-impersonate-v${CURL_IMPERSONATE_VERSION}.x86_64-linux-gnu.tar.gz")
  set(CURL_IMPERSONATE_SHA512
      "E09042E7E61AA0F066A78C1DBA596386E54403AA519A648092E208C859BA20B6A791D6454E3F2379AA31E15861174598B5AB080902452BB146A91C0E76D6C3AB")
else()
  message(FATAL_ERROR "curl-impersonate currently supports x64-windows and x64-linux only")
endif()

vcpkg_download_distfile(ARCHIVE
  URLS ${CURL_IMPERSONATE_ARCHIVE}
  FILENAME "libcurl-impersonate-v${CURL_IMPERSONATE_VERSION}-${VCPKG_TARGET_TRIPLET}.tar.gz"
  SHA512 ${CURL_IMPERSONATE_SHA512}
)

vcpkg_extract_source_archive(SOURCE_PATH
  ARCHIVE "${ARCHIVE}"
  NO_REMOVE_ONE_LEVEL
)

file(INSTALL "${SOURCE_PATH}/include/" DESTINATION "${CURRENT_PACKAGES_DIR}/include")
file(INSTALL "${SOURCE_PATH}/LICENSE" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}")

if(VCPKG_TARGET_IS_WINDOWS)
  file(INSTALL "${SOURCE_PATH}/lib/libcurl-impersonate_imp.lib"
       DESTINATION "${CURRENT_PACKAGES_DIR}/lib"
       RENAME "libcurl-impersonate.lib")
  file(INSTALL "${SOURCE_PATH}/lib/libcurl-impersonate.dll"
       DESTINATION "${CURRENT_PACKAGES_DIR}/bin")
else()
  file(GLOB CURL_IMPERSONATE_SHARED_LIBS "${SOURCE_PATH}/lib/libcurl-impersonate.so*")
  file(INSTALL ${CURL_IMPERSONATE_SHARED_LIBS} DESTINATION "${CURRENT_PACKAGES_DIR}/lib")
  file(INSTALL "${SOURCE_PATH}/lib/libcurl-impersonate.a"
       DESTINATION "${CURRENT_PACKAGES_DIR}/lib")
endif()

configure_file(
  "${CMAKE_CURRENT_LIST_DIR}/CURLConfig.cmake.in"
  "${CURRENT_PACKAGES_DIR}/share/curl/CURLConfig.cmake"
  @ONLY
)

file(WRITE "${CURRENT_PACKAGES_DIR}/share/curl-impersonate/copyright"
  "curl-impersonate bundles curl and third-party dependencies. See the installed LICENSE files.\n")

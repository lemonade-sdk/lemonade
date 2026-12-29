// The bundled libcurl must verify with the macOS trust store. A CA file found
// at build time would replace it, so roots added to a keychain would be ignored.

#include <cstdio>

#include <curl/curl.h>

int main() {
    const curl_version_info_data* info = curl_version_info(CURLVERSION_NOW);
    const char* ca_file = info->cainfo;
    const char* ca_path = info->capath;

    printf("[%s] no built-in CA file (%s)\n", ca_file ? "FAIL" : "PASS", ca_file ? ca_file : "none");
    printf("[%s] no built-in CA path (%s)\n", ca_path ? "FAIL" : "PASS", ca_path ? ca_path : "none");
    return ca_file || ca_path ? 1 : 0;
}

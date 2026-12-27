// Unit tests for Core — public API only (include/core/). No UI needed.
// Minimal harness: each *_test.cpp owns its checks; main() folds the fail counts (CTest reads exit code).
#include <cstdio>

int run_variables_export_tests();
int run_cache_config_tests();
int run_persistence_store_tests();
int run_collection_ordering_tests();
int run_environment_store_tests();
int run_app_config_store_tests();
int run_engine_import_tests();
int run_stream_sink_tests();
int run_ws_session_tests();
int run_sse_parser_tests();
int run_gql_ws_protocol_tests();
int run_mapper_roundtrip_tests();
int run_saga_tests();
int run_saga_protocol_tests();
int run_saga_cancel_tests();
int run_session_routing_tests();
int run_client_teardown_tests();
int run_send_validation_tests();
int run_repository_tests();
int run_import_service_tests();
int run_persistence_repo_tests();
int run_field_json_tests();
int run_gql_introspection_tests();
int run_oauth2_provider_tests();
int run_avro_serde_tests();
int run_soap_tests();
int run_ldap_tests();
int run_order_key_tests();
int run_env_crypto_tests();
int run_thread_pool_tests();
int run_stream_pool_tests();
int run_fs_util_tests();
int run_base64_tests();
int run_cache_codec_tests();
int run_ram_cache_driver_tests();
int run_disk_cache_driver_tests();
int run_disk_cache_recovery_tests();
int run_response_cache_tests();

int main() {
    int failed = 0;
    failed += run_variables_export_tests();
    failed += run_cache_config_tests();
    failed += run_persistence_store_tests();
    failed += run_collection_ordering_tests();
    failed += run_environment_store_tests();
    failed += run_app_config_store_tests();
    failed += run_engine_import_tests();

    failed += run_stream_sink_tests();
    failed += run_ws_session_tests();
    failed += run_sse_parser_tests();
    failed += run_gql_ws_protocol_tests();
    failed += run_mapper_roundtrip_tests();
    failed += run_saga_tests();
    failed += run_saga_protocol_tests();
    failed += run_saga_cancel_tests();
    failed += run_session_routing_tests();
    failed += run_client_teardown_tests();
    failed += run_send_validation_tests();
    failed += run_repository_tests();
    failed += run_import_service_tests();
    failed += run_persistence_repo_tests();
    failed += run_field_json_tests();
    failed += run_gql_introspection_tests();
    failed += run_oauth2_provider_tests();
    failed += run_avro_serde_tests();
    failed += run_soap_tests();
    failed += run_order_key_tests();
    failed += run_ldap_tests();
    failed += run_env_crypto_tests();
    failed += run_thread_pool_tests();
    failed += run_stream_pool_tests();
    failed += run_fs_util_tests();
    failed += run_base64_tests();
    failed += run_cache_codec_tests();
    failed += run_ram_cache_driver_tests();
    failed += run_disk_cache_driver_tests();
    failed += run_disk_cache_recovery_tests();
    failed += run_response_cache_tests();

    std::printf("\n==== core_tests: %d failed ====\n", failed);
    return failed == 0 ? 0 : 1;
}

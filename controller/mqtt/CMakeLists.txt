# 传输库只负责设备主题、TLS、会话和包号。
# 真实配置解析和业务请求由使用它的应用负责。
add_library(cubee_mqtt STATIC client.c)
target_include_directories(cubee_mqtt PUBLIC include)
target_compile_definitions(cubee_mqtt PRIVATE CUBEE_CA_BUNDLE="${CUBEE_CA_BUNDLE}")
target_link_libraries(cubee_mqtt PUBLIC cubee_messages PRIVATE libcurl_static mbedcrypto)

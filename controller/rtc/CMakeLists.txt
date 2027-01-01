# WebRTC 适配层独占 KVS 头文件和回调。只有内部发布接口能访问 PeerConnection。
# 此目标不引入信令连接、HTTP 或 LiveKit 消息描述表。
add_library(cubee_publisher STATIC webrtc/publisher.c webrtc/layout.c)
# 内部头只对发布适配和房间实现可见，不能传给直播业务。
target_include_directories(cubee_publisher PRIVATE include internal)
# 只有包含 KVS 系统头的编译单元需要默认 BSD 类型。
target_compile_definitions(cubee_publisher PRIVATE _DEFAULT_SOURCE)
target_link_libraries(cubee_publisher PRIVATE cubee_peer cubee_source)

# 上层只见本地房间、授权与帧接口，无需了解 protobuf 或 WebRTC SDK 结构体。
add_library(cubee_rtc STATIC livekit/direct.c livekit/room.c livekit/track_source.c livekit/signal.c livekit/messages.c livekit/probe.c)
target_include_directories(cubee_rtc PUBLIC include PRIVATE internal)
# 信任根来自设备镜像。
# 房间授权和测试均不允许关闭证书校验。
target_compile_definitions(cubee_rtc PRIVATE CUBEE_CA_BUNDLE="${CUBEE_CA_BUNDLE}")
target_link_libraries(cubee_rtc PUBLIC cubee_frames PRIVATE cubee_publisher cubee_livekit_protocol
    cubee_source libcurl_static mbedcrypto)

if(BUILD_TESTING)
    # 模拟器只执行 C 客户端。签发临时证书的服务始终留在开发机。
    cubee_test(cubee-signal-test tests/signal_test.c cubee_rtc)
    # 白盒测试可以直接构造分片和错误消息，正式应用只通过房间发送。
    target_include_directories(cubee-signal-test PRIVATE livekit)
    add_test(NAME controller-wss COMMAND python3 -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/wss_fixture.py
             ${CMAKE_CROSSCOMPILING_EMULATOR} $<TARGET_FILE:cubee-signal-test>)
    set_tests_properties(controller-wss PROPERTIES TIMEOUT 25)

    # 回环测试需要构造第二个真实 Peer，显式赋予它私有头访问权。
    # 业务和集成测试仍只允许从公开房间入口调用。
    cubee_test(cubee-rtc-test tests/rtc_test.c cubee_rtc cubee_publisher cubee_peer cubee_livekit_protocol)
    target_include_directories(cubee-rtc-test PRIVATE internal)
    # 仅在回环测试核对提交给 SCTP 的实际发送选项，数据包仍经原库投递。
    # 两端在同一个测试进程，设备程序没有链接包装器。
    target_include_directories(cubee-rtc-test SYSTEM PRIVATE "${DEPS}/usrsctp/usrsctplib")
    target_link_options(cubee-rtc-test PRIVATE -Wl,--wrap=usrsctp_sendv)
    target_compile_definitions(cubee-rtc-test PRIVATE _DEFAULT_SOURCE)
    # 双端协商需要同时完成两种编码和数据通道的收发。
    add_test(NAME controller-loopback COMMAND cubee-rtc-test)
    # 真实直连视频握手，房间边界用内存消息替代，核对分片与停发条件。
    cubee_test(cubee-direct-test tests/direct_test.c cubee_rtc cubee_publisher cubee_peer)
    target_include_directories(cubee-direct-test PRIVATE internal)
    target_compile_definitions(cubee-direct-test PRIVATE _DEFAULT_SOURCE)
    # 替代原轨计数并核对回收线程，直连的发帧和关闭仍由真实 SDK 完成。
    target_link_options(cubee-direct-test PRIVATE -Wl,--wrap=cubee_publish_frame,--wrap=cubee_publisher_close)
    add_test(NAME controller-direct COMMAND cubee-direct-test)
    set_tests_properties(controller-direct PROPERTIES TIMEOUT 20)
    set_tests_properties(controller-loopback PROPERTIES TIMEOUT 30)
endif()

if(BUILD_TESTING)
    # 该测试需要隔离网络和本地 LiveKit Server，由开发机脚本单独运行。
    # 集成测试端需要订阅视频并断言实际解包，正式 IPC 只能订阅授权语音。
    # 同一套收发代码单独编译，测试观察接口不会链接到产品。
    # 与独立模拟器验收端配合，只访问本机的临时授权夹具。
    cubee_test(cubee-independent-test tests/independent.c cubee_rtc)
    cubee_test(cubee-room-pair-test tests/room_pair.c cubee_rtc cubee_peer cubee_livekit_protocol cubee_source)
    # 仅在隔离测试拦截首轮 STUN 和延迟 Answer，以真实重协商和恢复收帧判定成功。
    target_link_options(cubee-room-pair-test PRIVATE -Wl,--wrap=sendto,--wrap=restartIce,--wrap=cubee_signal_read)
    target_sources(cubee-room-pair-test PRIVATE livekit/room.c webrtc/publisher.c)
    target_compile_definitions(cubee-room-pair-test PRIVATE CUBEE_TEST_RECEIVER _DEFAULT_SOURCE)
    target_include_directories(cubee-room-pair-test PRIVATE internal)
endif()

if(BUILD_TESTING)
    # 对讲音轨阶段回归只用合成参与者更新，不依赖外部 SFU 或真实麦克风。
    # 房间实现再次单独编译到测试内并开启白盒钩子，正式库不导出测试入口。
    cubee_test(cubee-voice-track-test tests/voice_track_test.c cubee_rtc cubee_publisher
               cubee_peer cubee_livekit_protocol cubee_source)
    target_sources(cubee-voice-track-test PRIVATE livekit/room.c)
    target_compile_definitions(cubee-voice-track-test PRIVATE CUBEE_TEST_RECEIVER _DEFAULT_SOURCE)
    target_include_directories(cubee-voice-track-test PRIVATE internal)
    add_test(NAME controller-voice-track COMMAND cubee-voice-track-test)
endif()

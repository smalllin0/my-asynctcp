idf_component_register(
    SRCS
        "src/AsyncClient.cc"
        "src/AsyncConnection.cc"
        "src/AsyncServer.cc"
        "src/ConnPool.cc"
        "src/ConnPump.cc"
        "src/ConnRegistry.cc"
        "src/ConnTransport.cc"
        "src/LwipWrapper.cc"
        "src/SendPool.cc"
    INCLUDE_DIRS
        "include"
    PRIV_INCLUDE_DIRS       #[[ 内部头：只有本组件的 .cc 能看到 ]]
        "src"
    REQUIRES
        "lwip"
        "freertos"
        "esp_netif"
        "esp_timer"
        "my-background"
    PRIV_REQUIRES           #[[ 只在.cc中用到的组件 ]]
        "my-sysinfo"
)

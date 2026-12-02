# 获取当前源文件所在目录的绝对路径
get_filename_component(SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}" ABSOLUTE)
file(GLOB SRC_LIST CONFIGURE_DEPENDS
    "${SRC_DIR}/*.cc"
    "${SRC_DIR}/*.cpp")

# 中间件实现与头文件放一起(middlewares/),逐目录收
file(GLOB MW_SRC CONFIGURE_DEPENDS
    "${SRC_DIR}/include/middlewares/*.cc"
    "${SRC_DIR}/include/middlewares/*.cpp")
file(GLOB HTTP_SRC CONFIGURE_DEPENDS "${SRC_DIR}/http/*.cpp")
file(GLOB TLS_SRC CONFIGURE_DEPENDS "${SRC_DIR}/tls/*.cpp")
list(APPEND SRC_LIST ${MW_SRC} ${HTTP_SRC} ${TLS_SRC})

# 使用 CACHE INTERNAL 确保变量在父级 CMake 中可见
set(src_gateway ${SRC_LIST} CACHE INTERNAL "gateway module sources")

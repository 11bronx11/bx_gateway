# 分四层收集源文件(aux_source_directory 不递归,逐目录收)
aux_source_directory(${CMAKE_CURRENT_SOURCE_DIR}/env/src  SRC_ENV)
aux_source_directory(${CMAKE_CURRENT_SOURCE_DIR}/core/src SRC_CORE)
aux_source_directory(${CMAKE_CURRENT_SOURCE_DIR}/net/src  SRC_NET)
aux_source_directory(${CMAKE_CURRENT_SOURCE_DIR}/misc/src SRC_MISC)
aux_source_directory(${CMAKE_CURRENT_SOURCE_DIR}/tls/src SRC_TLS)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    set(BRONX_CTX_ASM
        ${CMAKE_CURRENT_SOURCE_DIR}/core/asm/ctx_a64.S)
elseif(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64)$")
    set(BRONX_CTX_ASM
        ${CMAKE_CURRENT_SOURCE_DIR}/core/asm/ctx_x64.S)
else()
    message(FATAL_ERROR
        "Bronx fcontext backend does not support ${CMAKE_SYSTEM_PROCESSOR}")
endif()

# 使用 CACHE INTERNAL 确保变量在父级 CMake 中可见
set(src_bronx ${SRC_ENV} ${SRC_CORE} ${SRC_NET} ${SRC_MISC} ${SRC_TLS} ${BRONX_CTX_ASM}
    CACHE INTERNAL "bronx core sources")

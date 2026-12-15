# Solo los .c de src (antes *.* tambien metia archivos que no son codigo)
FILE(GLOB app_sources ${CMAKE_SOURCE_DIR}/src/*.c)

# La pagina del tablero web va incrustada en la flash (simbolo _binary_index_html_start)
idf_component_register(SRCS ${app_sources}
                       EMBED_TXTFILES web/index.html)

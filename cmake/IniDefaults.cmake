# Keep first-run and reset files identical to the release templates.
function(gplvr_embed_ini name)
    set(path "${CMAKE_CURRENT_LIST_DIR}/../config/${name}.ini")
    if(NOT CMAKE_SCRIPT_MODE_FILE)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
    endif()
    file(READ "${path}" content)
    string(REPLACE "\r\n" "\n" content "${content}")
    string(REPLACE "\\" "\\\\" content "${content}")
    string(REPLACE "\"" "\\\"" content "${content}")
    string(REPLACE "\n" "\\r\\n\"\n    \"" content "${content}")
    configure_file("${CMAKE_CURRENT_LIST_DIR}/IniTemplate.h.in"
                   "${GPLVR_STAMP_DIR}/${name}_ini.h" @ONLY NEWLINE_STYLE LF)
endfunction()

gplvr_embed_ini(gplvr)
gplvr_embed_ini(gplvr_camera)
gplvr_embed_ini(gplvr_mirrors)
gplvr_embed_ini(gplvr_pribluda)

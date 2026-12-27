build_lib_example(
  NAME dilated-wifi-taps
  SOURCE_FILES dilated-wifi-taps.cc
  LIBRARIES_TO_LINK
    ${libdilated-realtime}
    ${libtap-bridge}
    ${libwifi}
    ${libmobility}
)

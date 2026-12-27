# An ns-3 module. Link or copy this directory into ns-3's contrib/ as
# "dilated-realtime" and configure ns-3 as usual.
build_lib(
  LIBNAME dilated-realtime
  SOURCE_FILES
    model/dilated-realtime-simulator-impl.cc
  HEADER_FILES
    model/dilated-realtime-simulator-impl.h
  LIBRARIES_TO_LINK ${libcore}
)

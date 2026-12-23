set(OPTION_DEFAULT OFF)
set(OPTION_CLIENT_DEFAULT ON)
set(OPTION_SERVER_DEFAULT OFF)

if(WIN32)
  set(OPTION_CLIENT_DEFAULT OFF)
  message(WARNING "RDAccess channel not supported on windows")
endif()

define_channel_options(
  NAME
  "rdaccess"
  TYPE
  "dynamic"
  DESCRIPTION
  "RDAccess NVDA speech and braille relay"
  SPECIFICATIONS
  ""
  DEFAULT
  ${OPTION_DEFAULT}
  CLIENT_DEFAULT
  ${OPTION_CLIENT_DEFAULT}
  SERVER_DEFAULT
  ${OPTION_SERVER_DEFAULT}
)

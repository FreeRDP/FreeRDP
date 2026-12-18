set(OPTION_DEFAULT OFF)
set(OPTION_CLIENT_DEFAULT ON)
set(OPTION_SERVER_DEFAULT ON)

if(WIN32)
  set(OPTION_CLIENT_DEFAULT OFF)
  set(OPTION_SERVER_DEFAULT OFF)
  message(WARNING "SSH agent forwarding not supported on windows")
endif()

define_channel_options(
  NAME
  "sshagent"
  TYPE
  "dynamic"
  DESCRIPTION
  "SSH Agent Forwarding (experimental)"
  SPECIFICATIONS
  ""
  DEFAULT
  ${OPTION_DEFAULT}
  CLIENT_DEFAULT
  ${OPTION_CLIENT_DEFAULT}
  SERVER_DEFAULT
  ${OPTION_SERVER_DEFAULT}
)

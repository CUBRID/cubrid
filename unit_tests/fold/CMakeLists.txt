#
#  Copyright 2016 CUBRID Corporation
#
#   Licensed under the Apache License, Version 2.0 (the "License");
#   you may not use this file except in compliance with the License.
#   You may obtain a copy of the License at
#
#       http://www.apache.org/licenses/LICENSE-2.0
#
#   Unless required by applicable law or agreed to in writing, software
#   distributed under the License is distributed on an "AS IS" BASIS,
#   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#   See the License for the specific language governing permissions and
#   limitations under the License.
#
#


project(test_fold_project)

# Tests of the sessions that run inside the server: what a driver, a csql or a command tool sees.
# Every ctest item runs one test binary against a CUBRID root of its own (fold_test_env.hpp) and
# holds one of the port slots below, so `ctest -j` runs as many items at once as there are slots.
#   FOLD_TEST_PORT_BASE    cubrid_port_id of slot 0; slot n uses base + n
#   FOLD_TEST_BROKER_BASE  first broker port of slot 0; slot n uses base + 100 * n (100 ports each)
#   FOLD_TEST_PORT_SLOTS   number of slots
#   FOLD_TEST_RUN_DIR      where the roots are made; keep it short (unix socket paths hold 108 bytes)
# The ports must lie outside the range the kernel takes outgoing ports from (net.ipv4.ip_local_port_range): inside
# it, a connection of this host may hold a port for a moment and a broker or a server fails to listen on it.
set(FOLD_TEST_PORT_BASE 21500 CACHE STRING "cubrid_port_id of the first port slot of unit_tests/fold")
set(FOLD_TEST_BROKER_BASE 22000 CACHE STRING "first broker port of the first port slot of unit_tests/fold")
set(FOLD_TEST_PORT_SLOTS 4 CACHE STRING "number of port slots of unit_tests/fold")
if(EXISTS /proc/sys/net/ipv4/ip_local_port_range)
  file(READ /proc/sys/net/ipv4/ip_local_port_range fold_outgoing_ports)
  string(REGEX MATCHALL "[0-9]+" fold_outgoing_ports "${fold_outgoing_ports}")
  list(GET fold_outgoing_ports 0 fold_outgoing_first)
  list(GET fold_outgoing_ports 1 fold_outgoing_last)
  math(EXPR fold_port_last "${FOLD_TEST_PORT_BASE} + ${FOLD_TEST_PORT_SLOTS} - 1")
  math(EXPR fold_broker_last "${FOLD_TEST_BROKER_BASE} + 100 * ${FOLD_TEST_PORT_SLOTS} - 1")
  if((NOT fold_port_last LESS fold_outgoing_first AND NOT FOLD_TEST_PORT_BASE GREATER fold_outgoing_last)
      OR (NOT fold_broker_last LESS fold_outgoing_first AND NOT FOLD_TEST_BROKER_BASE GREATER fold_outgoing_last))
    message(FATAL_ERROR "unit_tests/fold: ports ${FOLD_TEST_PORT_BASE}-${fold_port_last} or "
      "${FOLD_TEST_BROKER_BASE}-${fold_broker_last} lie inside the outgoing port range "
      "${fold_outgoing_first}-${fold_outgoing_last}; set FOLD_TEST_PORT_BASE / FOLD_TEST_BROKER_BASE below it")
  endif()
endif()
set(FOLD_TEST_RUN_DIR "${CMAKE_BINARY_DIR}/ft" CACHE PATH "directory of the CUBRID roots of unit_tests/fold")

if(NOT TARGET GTest::gtest)
  include(FetchContent)
  FetchContent_Declare(
    googletest
    URL https://github.com/google/googletest/archive/52eb8108c5bdec04579160ae17225d66034bd723.zip
  )
  FetchContent_MakeAvailable(googletest)
endif()

# The last item of every run that has a fold item: nothing of the run is left (test_fold_no_leftovers.cpp).
add_executable(test_fold_no_leftovers test_fold_no_leftovers.cpp)
target_link_libraries(test_fold_no_leftovers PRIVATE GTest::gtest stdc++fs util pthread)
target_compile_features(test_fold_no_leftovers PRIVATE cxx_std_17)
add_test(NAME test_fold_no_leftovers COMMAND test_fold_no_leftovers)
set_tests_properties(test_fold_no_leftovers PROPERTIES TIMEOUT 30 LABELS "fold;test_fold_no_leftovers" FIXTURES_CLEANUP fold_suite
  ENVIRONMENT "FOLD_TEST_RUN_DIR=${FOLD_TEST_RUN_DIR};FOLD_TEST_BROKER_BASE=${FOLD_TEST_BROKER_BASE};FOLD_TEST_PORT_SLOTS=${FOLD_TEST_PORT_SLOTS}")

function(fold_check_test_timeouts)
  get_property(fold_tests DIRECTORY PROPERTY TESTS)
  foreach(fold_test IN LISTS fold_tests)
    get_test_property(${fold_test} TIMEOUT fold_timeout)
    if(NOT fold_timeout MATCHES "^[0-9]+$" OR fold_timeout LESS_EQUAL 0 OR fold_timeout GREATER 60)
      message(FATAL_ERROR
        "Test ${fold_test} in ${CMAKE_CURRENT_SOURCE_DIR} must have a positive TIMEOUT no greater than 60")
    endif()
    # a second label names the item's bundle, which the selective run samples by (tools/unit-select)
    get_test_property(${fold_test} LABELS fold_labels)
    list(LENGTH fold_labels fold_label_count)
    if(fold_label_count LESS 2)
      message(FATAL_ERROR "Test ${fold_test} in ${CMAKE_CURRENT_SOURCE_DIR} must have LABELS \"fold;<test binary>\"")
    endif()
  endforeach()
endfunction()
cmake_language(DEFER CALL fold_check_test_timeouts)

# fold_binary(<name> [CCI]): a test binary that drives the installed programs; it links no engine library.
# CCI: it also connects to brokers as a driver (fold_test_cci.hpp).
function(fold_binary name)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} PRIVATE GTest::gtest stdc++fs util pthread)
  target_compile_features(${name} PRIVATE cxx_std_17)
  if("${ARGN}" STREQUAL "CCI")
    target_link_libraries(${name} PRIVATE cascci)
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/cubrid-cci/src/cci)
  endif()
  if("${ARGN}" STREQUAL "CDC")
    target_link_libraries(${name} PRIVATE cubridcdc)
    target_include_directories(${name} PRIVATE ${CMAKE_SOURCE_DIR}/src/api)
  endif()
endfunction()

# The process variables of the code the server's threads run at once (a CAS's, a utility's, an HA daemon's): each
# one the server library's objects of that code hold must have a reason it is safe to share (#712).
fold_binary(test_fold_statics)
add_dependencies(test_fold_statics cubrid)
target_compile_definitions(test_fold_statics PRIVATE
  FOLD_STATICS_OBJECT_DIR="${CMAKE_BINARY_DIR}/cubrid/CMakeFiles/cubrid.dir")
add_test(NAME test_fold_statics COMMAND test_fold_statics "--gtest_filter=FoldStatics.*")
set_tests_properties(test_fold_statics PROPERTIES TIMEOUT 60 LABELS "fold;test_fold_statics")
# what the code of a tool's utility (#714) or the client half under a thin csql (#715) prints goes to the tool, not
# to the server's own stdout or stderr
add_test(NAME test_fold_tool_console COMMAND test_fold_statics "--gtest_filter=FoldToolConsole.*")
set_tests_properties(test_fold_tool_console PROPERTIES TIMEOUT 60 LABELS "fold;test_fold_statics")

# fold_item(<item> <binary> <timeout> <gtest filter>): one ctest item, and <item>_mc, the same tests on a
# server with use_system_malloc=yes under glibc's MALLOC_CHECK_=3 MALLOC_PERTURB_=165.
set(FOLD_TEST_ITEM_COUNT 0 CACHE INTERNAL "")
function(fold_item item binary timeout filter)
  foreach(variant "" "_mc")
    math(EXPR slot "${FOLD_TEST_ITEM_COUNT} % ${FOLD_TEST_PORT_SLOTS}")
    math(EXPR port "${FOLD_TEST_PORT_BASE} + ${slot}")
    math(EXPR broker_port "${FOLD_TEST_BROKER_BASE} + 100 * ${slot}")
    math(EXPR next "${FOLD_TEST_ITEM_COUNT} + 1")
    set(FOLD_TEST_ITEM_COUNT ${next} CACHE INTERNAL "")
    set(memcheck 0)
    if(variant STREQUAL "_mc")
      set(memcheck 1)
    endif()
    add_test(NAME ${item}${variant} COMMAND ${binary} "--gtest_filter=${filter}")
    set_tests_properties(${item}${variant} PROPERTIES
      TIMEOUT ${timeout}
      RESOURCE_LOCK fold_port_slot_${slot}
      LABELS "fold;${binary}"
      FIXTURES_REQUIRED fold_suite
      ENVIRONMENT "CUBRID=$ENV{CUBRID};FOLD_TEST_PORT=${port};FOLD_TEST_BROKER_PORT=${broker_port};FOLD_TEST_MEMCHECK=${memcheck};FOLD_TEST_RUN_DIR=${FOLD_TEST_RUN_DIR};FOLD_TEST_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR};${ARGN}"
    )
  endforeach()
endfunction()

# What the client half under a csql prints on the client's stdout: test_fold_csql_console.cpp, golden/csql_console/
fold_binary(test_fold_csql_console)
fold_item(test_fold_csql_console_trace test_fold_csql_console 60 "FoldCsqlConsole.UpdateStatisticsTrace")
fold_item(test_fold_csql_console_trigger test_fold_csql_console 60 "FoldCsqlConsole.TriggerTrace")
fold_item(test_fold_csql_console_method test_fold_csql_console 60 "FoldCsqlConsole.MethodDump")

# What the session of a csql does after a merge of the main line: test_fold_csql_session.cpp
fold_binary(test_fold_csql_session)
fold_item(test_fold_csql_admin_write_on_standby test_fold_csql_session 60 "FoldCsqlSession.AdminWritesOnStandby")
fold_item(test_fold_csql_sensitivity_label test_fold_csql_session 60 "FoldCsqlSession.SensitivityLabelGrade*")
fold_item(test_fold_csql_schema_undo test_fold_csql_session 60 "FoldCsqlSession.PreparedStatementAcrossSchemaUndo")
fold_item(test_fold_csql_long_names test_fold_csql_session 60 "FoldCsqlSession.NamesOfTheLargestLength")
fold_item(test_fold_csql_info_dba test_fold_csql_session 60 "FoldCsqlSession.InfoOfOtherSessionsIsForTheDbaGroup")
fold_item(test_fold_csql_deferred_trigger test_fold_csql_session 60 "FoldCsqlSession.DeferredTriggerRunsAtEachOptimizationLevel")

# The thin csql (local socket and database@host through a broker): test_fold_thin_csql.cpp
fold_binary(test_fold_thin_csql)
fold_item(test_fold_thin_csql_local test_fold_thin_csql 60 "FoldThinCsql.LocalStatementsRun:FoldThinCsql.LocalSessionTakesNoLogSlot:FoldThinCsql.SessionCommandsRun:FoldThinCsql.ErrorLineNumberCountsSessionCommandLines:FoldThinCsql.ResultLargerThanOneFrame")
fold_item(test_fold_thin_csql_interrupt test_fold_thin_csql 60 "FoldThinCsql.Interrupt*")
fold_item(test_fold_thin_csql_wire test_fold_thin_csql 60 "FoldThinCsql.LocalSocketRefusesOtherClientType:FoldThinCsql.LocalCancelNeedsTheSessionId:FoldThinCsql.ShellCommandIsRefusedByTheServer:FoldThinCsql.BrokerCancelNeedsTheSessionId:FoldThinCsql.BrokerSessionCannotClaimSysadm")
fold_item(test_fold_thin_csql_remote test_fold_thin_csql 60 "FoldThinCsql.Remote*")
fold_item(test_fold_thin_csql_admin test_fold_thin_csql 60 "FoldThinCsql.ReadOnlyBlocksWrite:FoldThinCsql.SysadmCheckpointAndKilltran:FoldThinCsql.SpacedbIsAdmitted:FoldThinCsql.TranlistIsAdmitted:FoldThinCsql.InteractivePasswordPrompt")
fold_item(test_fold_thin_csql_hangup test_fold_thin_csql 60 "FoldThinCsql.KilledClientsTransactionEnds:FoldThinCsql.ServerStopsWithRunningLocalSession:FoldThinCsql.ServerStopsMidFileStatementReportsLineAndServerDown:FoldThinCsql.ServerStopsWhileIdleReportsServerDownOnce")

# Logins of driver sessions and of a csql: test_fold_login.cpp
fold_binary(test_fold_login CCI)
fold_item(test_fold_login_accepted test_fold_login 60 "FoldLogin.UserWithPassword:FoldLogin.UserWithoutPassword:FoldLogin.Dba:FoldLogin.CsqlWithRightPassword")
fold_item(test_fold_login_refused test_fold_login 60 "FoldLogin.*IsRefused:FoldLogin.RefusedLoginsLeaveNoTransaction")
fold_item(test_fold_login_switch_user test_fold_login 60 "FoldLogin.SwitchUser*:FoldLogin.DbaSwitchesWithoutPassword")

# The write gates of a session by its broker's ACCESS_MODE and the server's read_only: test_fold_access_mode.cpp
fold_binary(test_fold_access_mode CCI)
fold_item(test_fold_access_mode_rw_ro test_fold_access_mode 60 "FoldAccessMode.ReadWriteBrokerRunsWrites:FoldAccessMode.ReadOnlyBrokerRefusesWritesAndGoesOn:FoldAccessMode.ReadOnlySessionLeavesReadWriteSessionAlone")
fold_item(test_fold_access_mode_slave_only test_fold_access_mode 60 "FoldAccessMode.SlaveOnlyBrokerRefusesSessionOnActiveServer")
fold_item(test_fold_access_mode_read_only_server test_fold_access_mode 60 "FoldAccessModeReadOnlyServer.*")

# What a JDBC and a CCI client with altHosts do when the first broker's session is refused: test_fold_alt_hosts.cpp
# (the JDBC side is java/AltHosts.java: the driver's own host list is what is tested)
fold_binary(test_fold_alt_hosts CCI)
fold_item(test_fold_alt_hosts_jdbc test_fold_alt_hosts 60 "FoldAltHosts.Jdbc*")
fold_item(test_fold_alt_hosts_cci test_fold_alt_hosts 60 "FoldAltHosts.Cci*")
fold_item(test_fold_alt_hosts_server_down test_fold_alt_hosts 60 "FoldAltHostsServerDown.*")

# The LOB storage requests of a driver session under the write gates: test_fold_lob_gate.cpp
fold_binary(test_fold_lob_gate CCI)
fold_item(test_fold_lob_gate_brokers test_fold_lob_gate 60 "FoldLobGate.*")
fold_item(test_fold_lob_gate_read_only_server test_fold_lob_gate 60 "FoldLobGateReadOnlyServer.*")

# A JDBC client's session after a yield and a resume, routines inside statements: test_fold_kept_session.cpp
# (the reconnect is the JDBC driver's: java/KeptSession.java)
fold_binary(test_fold_kept_session CCI)
fold_item(test_fold_kept_session_settings test_fold_kept_session 60 "FoldKeptSession.TransactionSettingsSurviveResume:FoldKeptSession.ClientParametersSurviveResume")
fold_item(test_fold_kept_session_login test_fold_kept_session 60 "FoldKeptSession.*Login*")
fold_item(test_fold_kept_session_routine test_fold_kept_session 60 "FoldKeptSession.Routine*")

# Query replacement whose BIND_MAP moves the binds, run by sessions at once: test_fold_query_replace.cpp (#712).
fold_binary(test_fold_query_replace CCI)
fold_item(test_fold_query_replace test_fold_query_replace 60 "FoldQueryReplace.*")

# The statement cache of a driver session: test_fold_statement_cache.cpp (the JDBC driver prepares and closes:
# java/StatementCache.java)
fold_binary(test_fold_statement_cache)
fold_item(test_fold_statement_cache_lookups test_fold_statement_cache 60 "FoldStatementCache.RepeatedPrepareSkipsPlanCacheLookups")
fold_item(test_fold_statement_cache_ddl test_fold_statement_cache 60 "FoldStatementCache.OtherSessionsDdlIsSeenByNextPrepare:FoldStatementCache.TwoSessionsPrepareSameTextAroundDdl")
fold_item(test_fold_statement_cache_resume test_fold_statement_cache 60 "FoldStatementCache.KeptCompilationsSurviveResume")

# The statement handles a rollback frees after a commit kept the holdable ones: test_fold_handle_bound.cpp (#724)
fold_binary(test_fold_handle_bound)
fold_item(test_fold_handle_bound test_fold_handle_bound 60 "FoldHandleBound.*")

# Requests outside the result, cut arguments and names that are too long, from a driver made by hand:
# test_fold_driver_requests.cpp
fold_binary(test_fold_driver_requests)
fold_item(test_fold_driver_requests test_fold_driver_requests 60 "FoldDriverRequests.*")

# A broker hands a driver's connection to the server: test_fold_handoff.cpp (Statement.cancel is the JDBC
# driver's: java/Handoff.java)
fold_binary(test_fold_handoff CCI)
fold_item(test_fold_handoff_wire test_fold_handoff 60 "FoldHandoff.ConnectReplyOfHandedOverSession:FoldHandoff.BrokerAnswersHealthCheck:FoldHandoff.CancelNeedsTheSessionsToken:FoldHandoff.TokenIsNotAThreadOfTheServer:FoldHandoff.SessionAnswersRequest")
fold_item(test_fold_handoff_jdbc test_fold_handoff 60 "FoldHandoff.JdbcStatementsCancelAndReconnect")
fold_item(test_fold_handoff_broker_restart test_fold_handoff 60 "FoldHandoffRestart.SurvivorOfBrokerRestartHoldsItsSlot")
fold_item(test_fold_handoff_server_restart test_fold_handoff 60 "FoldHandoffRestart.ServerRestartFreesDeadSessionsSlot:FoldHandoffRestart.ServerStopsWithOpenSession")

# KEEP_CONNECTION=AUTO: an idle session yields its slot and is resumed: test_fold_keep_connection.cpp
# (the JDBC driver's reconnect: java/KeepConnection.java)
fold_binary(test_fold_keep_connection CCI)
fold_item(test_fold_keep_connection_jdbc test_fold_keep_connection 60 "FoldKeepConnection.JdbcClientsShareOneSlotAndKeepTheirSessions:FoldKeepConnection.JdbcSessionInTransactionIsNotYielded")
fold_item(test_fold_keep_connection_resume_key test_fold_keep_connection 60 "FoldKeepConnection.ResumeNeedsSecretAndPassword:FoldKeepConnection.ResetYieldsAndSessionOutlivesBrokerRestart")
fold_item(test_fold_keep_connection_server_stop test_fold_keep_connection 60 "FoldKeepConnection.ServerStopsWithKeptAndOpenSession")
# every seat inside a transaction: the connect ends at the driver's connectTimeout, -21141 in plaintext, -21024 over TLS (#729)
fold_item(test_fold_keep_connection_busy_timeout test_fold_keep_connection 60 "FoldKeepConnection.BusyServerConnectTimesOutAtConnectTimeout")
fold_item(test_fold_keep_connection_busy_default test_fold_keep_connection 60 "FoldKeepConnection.BusyServerConnectTimesOutAtDefaultConnectTimeout")
fold_item(test_fold_keep_connection_busy_tls test_fold_keep_connection 60 "FoldKeepConnection.BusyServerTlsConnectTimesOutWaitingForTheAck")

# A session reads a request's header and body with one read (#726): test_fold_read_ahead.cpp (the stream's requests
# in one packet: test_fold_stream_upload)
fold_binary(test_fold_read_ahead CCI)
fold_item(test_fold_read_ahead_boundaries test_fold_read_ahead 60 "FoldReadAhead.RequestInOnePacket:FoldReadAhead.RequestByteByByte:FoldReadAhead.TwoRequestsInOnePacket:FoldReadAhead.BodyPastSixtyFourKilobytes")
fold_item(test_fold_read_ahead_ends test_fold_read_ahead 60 "FoldReadAhead.BytesLeftAtTheEndGoWithTheConnection:FoldReadAhead.PeerClosesInTheMiddleOfARequest:FoldReadAhead.SessionTimeoutInTheMiddleOfABody")
fold_item(test_fold_read_ahead_tls test_fold_read_ahead 60 "FoldReadAhead.TlsSessionRunsStatements")

# KEEP_CONNECTION=ON: a broker reset keeps the session, a socket failure, KILL TRANSACTION and SESSION_TIMEOUT end it,
# as a CAS of develop: test_fold_keep_on.cpp (the JDBC driver's reconnect: java/KeepOn.java)
fold_binary(test_fold_keep_on)
fold_item(test_fold_keep_on_idle test_fold_keep_on 60 "FoldKeepOn.IdleConnectionKeepsItsSession")
fold_item(test_fold_keep_on_reset test_fold_keep_on 60 "FoldKeepOn.BrokerResetKeepsSession")
fold_item(test_fold_keep_on_drop test_fold_keep_on 60 "FoldKeepOn.SocketFailureEndsSession")
fold_item(test_fold_keep_on_kill test_fold_keep_on 60 "FoldKeepOn.KillTransactionEndsSession")
fold_item(test_fold_keep_on_timeout test_fold_keep_on 60 "FoldKeepOn.SessionTimeoutOutsideTransactionEndsSession")

# A kept session nobody resumes expires: test_fold_session_expiry.cpp (its server's session timeout and control
# daemon period are shortened through the environment a unit test build reads)
fold_binary(test_fold_session_expiry CCI)
fold_item(test_fold_session_expiry test_fold_session_expiry 60 "FoldSessionExpiry.*")


# The byte-stream requests of a driver session: test_fold_stream.cpp. The echo stream kinds exist in a debug
# build only (OptDebug, Debug); another build runs the items that need none.
fold_binary(test_fold_stream)
if(CMAKE_BUILD_TYPE MATCHES "Debug")
  fold_item(test_fold_stream_upload test_fold_stream 60 "FoldStreamUpload.*")
  fold_item(test_fold_stream_download test_fold_stream 60 "FoldStreamDownload.*")
  fold_item(test_fold_stream_sessions test_fold_stream 60 "FoldStreamSessions.*")
  fold_item(test_fold_stream_cancel test_fold_stream 60 "FoldStreamCancel.*")
  fold_item(test_fold_stream_kept_session test_fold_stream 60 "FoldStreamKeptSession.*" "FOLD_TEST_MAX_CLIENTS=10")
  fold_item(test_fold_stream_read_only_server test_fold_stream 60 "FoldStreamReadOnlyServer.UploadIsRefusedDownloadIsServed")
else()
  fold_item(test_fold_stream_without_kinds test_fold_stream 60 "FoldStreamWithoutKinds.*")
  fold_item(test_fold_stream_read_only_server test_fold_stream 60 "FoldStreamReadOnlyServer.WithoutKindsChunkIsRefusedByWriteCheck")
endif()

# Statements of a driver session compiled and executed inside the server, by stage of the client half that the
# statement goes through (authorization, parser, request boundary, workspace, parameters, grants, routines,
# nesting limit): test_fold_wire.cpp
fold_binary(test_fold_wire CCI)
foreach(stage s0 a1 a2 a3 a4 a5 a6 a7 a8)
  fold_item(test_fold_wire_${stage} test_fold_wire 60 "Cases/FoldWire.Statement/${stage}_*")
endforeach()

# CUBRID Manager's database tasks in libcmdep (#718): test_fold_cmdep.cpp, cmdep/, golden/cmdep/; fold_cmdep_run runs
# a script of tasks through the library
add_executable(fold_cmdep_run fold_cmdep_run.c)
target_link_libraries(fold_cmdep_run PRIVATE ${CMAKE_DL_LIBS})
fold_binary(test_fold_cmdep)
add_dependencies(test_fold_cmdep fold_cmdep_run)
target_compile_definitions(test_fold_cmdep PRIVATE FOLD_CMDEP_RUN="$<TARGET_FILE:fold_cmdep_run>")
fold_item(test_fold_cmdep_login test_fold_cmdep 60 "FoldCmdep.Login:FoldCmdep.NeedsNoClientLibrary")
fold_item(test_fold_cmdep_userinfo test_fold_cmdep 60 "FoldCmdep.Userinfo")
fold_item(test_fold_cmdep_class_info test_fold_cmdep 60 "FoldCmdep.ClassInfo")
fold_item(test_fold_cmdep_class test_fold_cmdep 60 "FoldCmdep.Class")
fold_item(test_fold_cmdep_triggerinfo test_fold_cmdep 60 "FoldCmdep.Triggerinfo")
fold_item(test_fold_cmdep_optimizedb test_fold_cmdep 60 "FoldCmdep.Optimizedb")
fold_item(test_fold_cmdep_users test_fold_cmdep 60 "FoldCmdep.Users")
fold_item(test_fold_cmdep_update_attribute test_fold_cmdep 60 "FoldCmdep.UpdateAttribute")
fold_item(test_fold_cmdep_server_down test_fold_cmdep 60 "FoldCmdep.ServerDown")

# The command tools that look a running server up: test_fold_util_lookup.cpp, golden/util_lookup/
fold_binary(test_fold_util_lookup)
fold_item(test_fold_util_lookup_lockdb test_fold_util_lookup 60 "FoldUtilLookup.Lockdb")
fold_item(test_fold_util_lookup_tranlist test_fold_util_lookup 60 "FoldUtilLookup.Tranlist")
fold_item(test_fold_util_lookup_killtran test_fold_util_lookup 60 "FoldUtilLookup.Killtran*")
fold_item(test_fold_util_lookup_plandump test_fold_util_lookup 60 "FoldUtilLookup.Plandump")
fold_item(test_fold_util_lookup_paramdump test_fold_util_lookup 60 "FoldUtilLookup.Paramdump")
fold_item(test_fold_util_lookup_statdump test_fold_util_lookup 60 "FoldUtilLookup.Statdump*")
fold_item(test_fold_util_lookup_acldb test_fold_util_lookup 60 "FoldUtilLookup.Acldb")
fold_item(test_fold_util_lookup_spacedb test_fold_util_lookup 60 "FoldUtilLookup.Spacedb")
fold_item(test_fold_util_lookup_memmon test_fold_util_lookup 60 "FoldUtilLookup.Memmon")
fold_item(test_fold_util_lookup_changemode_rkcheck test_fold_util_lookup 60 "FoldUtilLookup.Changemode:FoldUtilLookup.Rkcheck")
fold_item(test_fold_util_lookup_errors test_fold_util_lookup 60 "FoldUtilLookup.DatabaseNameErrors")
fold_item(test_fold_util_lookup_connections test_fold_util_lookup 60 "FoldUtilLookup.RunningToolAndItsDeath:FoldUtilLookup.AdminToolConnectsWhenServerIsFull")
fold_item(test_fold_util_lookup_dba_password test_fold_util_lookup 60 "FoldUtilLookup.DbaPassword")
fold_item(test_fold_util_lookup_server_down test_fold_util_lookup 60 "FoldUtilLookup.ServerDown")

# The command tools whose work the server does: test_fold_util_work.cpp, golden/util_work/. One test per item:
# the golden output of a case holds for a database that only its own test has worked on.
fold_binary(test_fold_util_work)
foreach(test Checkdb Vacuumdb Cleanfiledb Addvoldb Tde TdeKeyGenerationsAtOnce Checksumdb Backupdb BackupdbToPipe
    BackupdbAsksBeforeRemovingBackup BackupdbIntoDirectoryOfEarlierBackups DbaPasswordOnWorkedDatabase BackupdbInterrupted BackupdbToolDies BackupdbWhileAnotherRuns
    DatabaseNameErrorsAndClientServerOnly DbaPassword ServerDownAndStandalone)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_util_work_${lower} test_fold_util_work 60 "FoldUtilWork.${test}")
endforeach()
foreach(test Options PromptHoldsTheRequest SummaryIsPagedOnTerminal SummaryOnTerminalWhoseInputEnds)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_util_work_flashback_${lower} test_fold_util_work 60 "FoldUtilWorkFlashback.${test}")
endforeach()

# compactdb, loaddb, unloaddb: test_fold_util_load.cpp, golden/util_load/. One test per item, on its own database.
fold_binary(test_fold_util_load)
foreach(test Compactdb CompactdbWhileClassIsLocked CompactdbDbaPassword CompactdbToolInterruptedAndKilled Loaddb
    LoaddbTwoAtOnce LoaddbDbaPasswordAndDatabaseNames LoaddbToolInterruptedAndKilled
    LoaddbFileErrorReachesTool)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_util_load_${lower} test_fold_util_load 60 "FoldUtilLoad.${test}")
endforeach()
foreach(test Unloaddb UnloaddbByThreadsAndProcesses UnloaddbPathsAndModes UnloadedDataLoadsAgain
    UnloaddbDbaPasswordAndDatabaseNames ServerDownAndStandalone UnloaddbHashFileErrorReachesTool PipesOfTheShell)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_util_load_${lower} test_fold_util_load 60 "FoldUtilUnload.${test}")
endforeach()
foreach(test UnloaddbToolInterruptedAndKilled UnloaddbExtractorThreads UnloaddbExtractorThreadsWithOptions
    UnloaddbExtractorThreadsVerboseAndSampling UnloaddbExtractorThreadsCompressedAndProcesses
    UnloaddbExtractorThreadsStopped)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_util_load_${lower} test_fold_util_load 60 "FoldUtilUnloadBig.${test}")
endforeach()

# loaddb and unloaddb as tools of another host (FOLD_TEST_REMOTE=1, golden/util_load_remote/): the same tests inside
# a network namespace of their own (unshare -r -n, slirp4netns: no privilege), and the cases only such a tool has.
foreach(test Loaddb LoaddbTwoAtOnce LoaddbDbaPasswordAndDatabaseNames LoaddbToolInterruptedAndKilled
    LoaddbFileErrorReachesTool)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_util_remote_${lower} test_fold_util_load 60 "FoldUtilLoad.${test}" "FOLD_TEST_REMOTE=1")
endforeach()
foreach(test Unloaddb UnloaddbByThreadsAndProcesses UnloaddbPathsAndModes UnloadedDataLoadsAgain
    UnloaddbDbaPasswordAndDatabaseNames RemoteToolFilesThatCannotBeUsed UnloaddbHashFileErrorReachesTool)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_util_remote_${lower} test_fold_util_load 60 "FoldUtilUnload.${test}" "FOLD_TEST_REMOTE=1")
endforeach()
foreach(test UnloaddbToolInterruptedAndKilled UnloaddbExtractorThreads UnloaddbExtractorThreadsWithOptions
    UnloaddbExtractorThreadsVerboseAndSampling UnloaddbExtractorThreadsCompressedAndProcesses
    UnloaddbExtractorThreadsStopped)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_util_remote_${lower} test_fold_util_load 60 "FoldUtilUnloadBig.${test}" "FOLD_TEST_REMOTE=1")
endforeach()

# A thin command tool is taken only from the server's OS user: test_fold_tool_user.cpp.
fold_binary(test_fold_tool_user)
fold_item(test_fold_tool_user test_fold_tool_user 60 "FoldToolUser.*")
fold_item(test_fold_util_remote_unloaddbstoppedandkilledhere test_fold_util_load 60
  "FoldUtilUnloadBig.RemoteUnloaddbStoppedAndKilledHere" "FOLD_TEST_REMOTE=1")
fold_item(test_fold_util_remote_loaddbstoppedandkilledhere test_fold_util_load 60
  "FoldUtilLoad.RemoteLoaddbStoppedAndKilledHere" "FOLD_TEST_REMOTE=1")

# The CDC API (libcubridcdc) on its fold session: test_fold_cdc.cpp; built again with FOLD_CDC_SEATS for the seat of a
# running consumer, on a server with max_clients=10.
fold_binary(test_fold_cdc CDC)
fold_item(test_fold_cdc_login test_fold_cdc 60 "FoldCdc.LoginOutcomes")
fold_item(test_fold_cdc_extract test_fold_cdc 60 "FoldCdc.ExtractsChanges")
fold_item(test_fold_cdc_takeover test_fold_cdc 60 "FoldCdc.TakeoverEndsOldOwner")
fold_item(test_fold_cdc_killed test_fold_cdc 60 "FoldCdc.KilledConsumerReconnects")
fold_item(test_fold_cdc_adjusted test_fold_cdc 60 "FoldCdc.FindLsaTellsAnAdjustedPosition")
fold_item(test_fold_cdc_lob test_fold_cdc 60 "FoldCdc.ExtractsLobValues")
add_executable(test_fold_cdc_seats test_fold_cdc.cpp)
target_link_libraries(test_fold_cdc_seats PRIVATE GTest::gtest stdc++fs util pthread cubridcdc)
target_include_directories(test_fold_cdc_seats PRIVATE ${CMAKE_SOURCE_DIR}/src/api)
target_compile_definitions(test_fold_cdc_seats PRIVATE FOLD_CDC_SEATS)
target_compile_features(test_fold_cdc_seats PRIVATE cxx_std_17)
fold_item(test_fold_cdc_seats test_fold_cdc_seats 60 "FoldCdcSeats.*")

# A client of another host that names paths of the server's host: test_fold_remote_client.cpp, golden/remote_client/.
fold_binary(test_fold_remote_client)
fold_item(test_fold_remote_client test_fold_remote_client 60 "FoldRemoteClient.*")

# A tool's connect is bounded by connection_timeout: test_fold_connect_limit.cpp.
fold_binary(test_fold_connect_limit)
foreach(test HostThatCannotBeReached ServerThatDoesNotAnswer MasterThatDoesNotAnswer PortThatRefuses)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_connect_limit_${lower} test_fold_connect_limit 60 "FoldConnectLimit.${test}")
endforeach()
fold_item(test_fold_connect_limit_loginthattakeslonger test_fold_connect_limit 60
  "FoldConnectLimit.LoginThatTakesLongerThanTheLimit" "FOLD_TEST_LOGIN_HOLD_MSECS=4000")

# A broker's wait for the server to take a handed-over connection: test_fold_broker_wait.cpp.
fold_binary(test_fold_broker_wait CCI)
fold_item(test_fold_broker_wait test_fold_broker_wait 60 "FoldBrokerWait.*")

# Sessions and the request pool's concurrency slots: test_fold_request_slot.cpp.
fold_binary(test_fold_request_slot)
fold_item(test_fold_request_slot_sleepingstatementsholdupnobody test_fold_request_slot 60
  "FoldRequestSlot.SleepingStatementsHoldUpNobody")

# The end of a session's request: test_fold_request_boundary.cpp.
fold_binary(test_fold_request_boundary)
foreach(test WaiterWakesAtEndOfNextRequest NextStatementWaitsWholeLockTimeout WaiterWakesAtEndOfNestedRequest
    StatementsAreCountedAsRequests ShowThreadsNamesRequestOfSession PrivateHeapIsClearedAtRequestEnd)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_request_boundary_${lower} test_fold_request_boundary 60 "FoldRequestBoundary.${test}")
endforeach()

# A statement whose interrupt, lock timeout or deadlock was cleared sends nothing more (CBRD-27549):
# test_fold_stmt_fail.cpp. The cleared interrupt is a fault injection, which a debug build only has (OptDebug, Debug).
fold_binary(test_fold_stmt_fail CCI)
set(stmt_fail_tests ThinToolHasNoStatementToFail LockTimeoutTheServerIgnoresFailsNothing
    ContinueOnErrorCsqlEndsOnAFailedStatement)
if(CMAKE_BUILD_TYPE MATCHES "Debug")
  list(APPEND stmt_fail_tests CsqlStatementSendsNothingAfterClearedError DriverStatementSendsNothingAfterClearedError)
endif()
foreach(test ${stmt_fail_tests})
  string(TOLOWER ${test} lower)
  fold_item(test_fold_stmt_fail_${lower} test_fold_stmt_fail 60 "FoldStmtFail.${test}")
endforeach()

# KILL TRANSACTION against a driver session, the names of the sessions and of their threads: test_fold_kill_transaction.cpp.
fold_binary(test_fold_kill_transaction CCI)
foreach(test KillEndsSleepingStatement KillEndsStatementWaitingForRowLock KillOfIdleSessionReleasesItsRow
    TransactionsNameTheirClients SessionAndAdoptionThreadsAreNamed)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_kill_transaction_${lower} test_fold_kill_transaction 60 "FoldKillTransaction.${test}")
endforeach()

# 'cubrid broker status' rows of a DIRECT_HANDOFF broker's sessions: test_fold_broker_status.cpp.
fold_binary(test_fold_broker_status CCI)
fold_item(test_fold_broker_status_rows test_fold_broker_status 60 "FoldBrokerStatus.SessionsAreShownAsRows")
fold_item(test_fold_broker_status_full_server test_fold_broker_status 60 "FoldBrokerStatus.SessionsOfFullServerAreListed"
  "FOLD_TEST_MAX_CLIENTS=10")

# The DBA reserve (reserved_dba_clients) of a server whose normal seats are full: test_fold_dba_reserve.cpp.
fold_binary(test_fold_dba_reserve CCI)
fold_item(test_fold_dba_reserve_connects test_fold_dba_reserve 60 "FoldDbaReserve.DbaConnectsWhenNormalSeatsAreFull")
fold_item(test_fold_dba_reserve_full test_fold_dba_reserve 60 "FoldDbaReserve.ReserveFullRefusesTheNextDba")
fold_item(test_fold_dba_reserve_moves test_fold_dba_reserve 60 "FoldDbaReserve.ReservedDbaMovesToAFreedNormalSeat")
fold_item(test_fold_dba_reserve_waits test_fold_dba_reserve 60 "FoldDbaReserve.PublicWaitsForTheSeatGivenBack")
fold_item(test_fold_dba_reserve_other_db test_fold_dba_reserve 60 "FoldDbaReserve.OtherDatabaseConnectsWhenFirstServerIsFull")
fold_item(test_fold_dba_reserve_kill_broker test_fold_dba_reserve 60 "FoldDbaReserve.BrokerKilledWhileConnectionWaitsLeavesServerHealthy")
fold_item(test_fold_dba_reserve_kill_server test_fold_dba_reserve 60 "FoldDbaReserve.ServerKilledWhileConnectionWaitsTurnsWaiterAway")
# a public connect on a full server ends at the driver's connectTimeout with -21141, in plaintext and over TLS (#729)
fold_item(test_fold_dba_reserve_public_timeout test_fold_dba_reserve 60 "FoldDbaReserve.PublicConnectTimesOutWaitingForANormalSeat")
fold_item(test_fold_dba_reserve_public_tls_timeout test_fold_dba_reserve 60 "FoldDbaReserve.PublicTlsConnectTimesOutWaitingOnAReserveSeat")

# A session's memory against APPL_SERVER_MAX_SIZE and its hard limit, PSIZE: test_fold_memory_limit.cpp,
# java/MemoryLimit.java (the reconnects are the JDBC driver's)
fold_binary(test_fold_memory_limit CCI)
fold_item(test_fold_memory_psize test_fold_memory_limit 60 "FoldMemoryLimit.PsizeIsTheSessionMemory")
fold_item(test_fold_memory_soft test_fold_memory_limit 60 "FoldMemoryLimit.SoftLimit*")
fold_item(test_fold_memory_hard test_fold_memory_limit 60 "FoldMemoryLimit.HardLimitStopsStatementAndRollsBack")

# Statements with a long list or a long chain of set operations on a session thread with a small stack:
# test_fold_long_list.cpp
fold_binary(test_fold_long_list CCI)
fold_item(test_fold_long_list_values test_fold_long_list 60 "FoldLongList.ValuesListInserts")
fold_item(test_fold_long_list_in test_fold_long_list 60 "FoldLongList.InListSelects")
fold_item(test_fold_long_list_in_semantics test_fold_long_list 60 "FoldLongList.InListSemanticsAndIndexPlans")
fold_item(test_fold_long_list_set_op test_fold_long_list 60 "FoldLongList.SetOperationChainsStopAtTheRecursionLimit")

# The server memory limit, max_server_memory_size: test_fold_server_memory.cpp, java/MemoryLimit.java
fold_binary(test_fold_server_memory)
fold_item(test_fold_server_memory_refusal test_fold_server_memory 60 "FoldServerMemory.*")

# One broker in front of two databases: test_fold_two_databases.cpp, java/TwoDatabaseCancel.java.
fold_binary(test_fold_two_databases CCI)
foreach(test SessionsResolveObjectDomains SurvivorOfBrokerRestartHoldsNoSeatOfOtherDatabase
    DatabaseDownOrUnknownIsItsOwnConnectError
    CancelReachesOnlyItsSession BrokerHasNoCasProcess SlaveOnlyBrokerRefusesSession IdleSessionOfOtherDatabaseHoldsNothingUp
    StoppedServerHoldsUpOnlyItsDatabase BrokerChangerReachesSessionsOfBothServers BoundStringOfTwentyMebibytes)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_two_databases_${lower} test_fold_two_databases 60 "FoldTwoDatabases.${test}")
endforeach()

# One SSL broker in front of two databases, the driver naming its database before TLS: test_fold_ssl_databases.cpp.
fold_binary(test_fold_ssl_databases CCI)
foreach(test NamedDatabaseIsReachedOverTls UnknownDatabaseIsDevelopsConnectError
    DriverNamingNoDatabaseGoesToDefaultOrIsRefused HealthCheckIsHandedToAServer)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_ssl_databases_${lower} test_fold_ssl_databases 60 "FoldSslDatabases.${test}")
endforeach()

# DBLINK to a CUBRID of the same and of an earlier release: test_fold_dblink_release.cpp. The earlier release is an
# install the build is given: -DFOLD_TEST_OLD_RELEASE=<install>; without it, that item is not registered.
set(FOLD_TEST_OLD_RELEASE "" CACHE PATH "an install of an earlier CUBRID release, the far end of a DBLINK test")
fold_binary(test_fold_dblink_release)
fold_item(test_fold_dblink_release_same test_fold_dblink_release 60 "FoldDblinkRelease.SameReleaseIsLinked")
if(FOLD_TEST_OLD_RELEASE)
  fold_item(test_fold_dblink_release_earlier test_fold_dblink_release 60 "FoldDblinkRelease.EarlierReleaseIsRefused"
    "FOLD_TEST_OLD_RELEASE=${FOLD_TEST_OLD_RELEASE}")
endif()

# What a CAS did for its connection, done by the server's session: test_fold_session_logs.cpp, java/SessionLogs.java.
fold_binary(test_fold_session_logs CCI)
foreach(test SqlLogSlowLogAndAccessLogOfConnection EverySessionWritesLogOfItsIndex ClientAddressOutsideAccessFileIsRejected
    BrokerChangerReachesLiveSession BrokerResetYieldsIdleSession StatusRowAndKilltranOfSession TlsClientIsServedByServer
    DdlAuditLogIsWrittenBySession GeneratedKeysAndBatchBindsInSlowLog BrokerCapsPreparedStatements)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_session_logs_${lower} test_fold_session_logs 60 "FoldSessionLogs.${test}")
endforeach()

# The broker's SQL_LOG2 (query plan log) of a session: test_fold_sql_log2.cpp, golden/sql_log2/.
fold_binary(test_fold_sql_log2 CCI)
foreach(test SessionWritesPlanOfEachStatement TwoSessionsWriteTwoFiles BrokerChangerTurnsPlanLogOnAndOff)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_sql_log2_${lower} test_fold_sql_log2 60 "FoldSqlLog2.${test}")
endforeach()

# Which sessions write the SQL log, and the SQL a dying server leaves: test_fold_sql_log_units.cpp.
fold_binary(test_fold_sql_log_units CCI)
foreach(test OnlyNamedUsersAreLogged OnlyNamedClientAddressesAreLogged OneSessionIsTurnedOnByItsLogFileNumber
    DyingServerLeavesStatementsInExecution CrashOfStatementThreadLeavesStatementsInExecution
    DyingServerDoesNotWritePasswordStatement DyingServerLeavesExecuteArrayBinds DyingServerLeavesBatchStatements)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_sql_log_units_${lower} test_fold_sql_log_units 60 "FoldSqlLogUnits.${test}")
endforeach()

# The crash block record: a statement whose compile crashed the server twice is refused at the next boot:
# test_fold_crash_block.cpp (gdb makes the faults).
fold_binary(test_fold_crash_block CCI)
foreach(test ClientHalfCrashBlocksAtSecondLine OwnAbortInClientHalfIsRecorded ServerHalfCrashIsNotRecorded
    UserSignalIsNotRecorded RemovedLinesAndOtherBuildDoNotBlock BatchIsKeyedAndRefusedWhole
    RecordIsMadeByTheFirstLineAndGoesWithTheDatabase)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_crash_block_${lower} test_fold_crash_block 60 "FoldCrashBlock.${test}")
endforeach()

# db@host connections by where they come from and whether they carry the password: test_fold_remote_admission.cpp,
# golden/remote_admission/.
fold_binary(test_fold_remote_admission)
foreach(test WithoutDbaPassword WithDbaPassword InterruptFromAnotherHost LoadAndUnloadOfPublicUser
    FirstFrameFromAnotherHost WordOfOsUserIsTakenFromOwnAddressOnly)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_remote_admission_${lower} test_fold_remote_admission 60 "FoldRemoteAdmission.${test}")
endforeach()

# The plans of a session under four confs of the server: test_fold_planner_conf.cpp, golden/planner_conf/.
fold_binary(test_fold_planner_conf CCI)
foreach(conf tm_no tm_yes tm_no_conf16 tm_yes_conf16)
  fold_item(test_fold_planner_conf_${conf} test_fold_planner_conf 60 "FoldPlannerConf.PlansOfSessionUnderServerConf"
    "FOLD_TEST_PLANNER_CONF=${conf}")
endforeach()

# The charset and collation of a driver's string bind under two confs of the server: test_fold_string_bind.cpp,
# golden/string_bind/ (#722).
fold_binary(test_fold_string_bind CCI)
foreach(conf coll_unset coll_set)
  fold_item(test_fold_string_bind_${conf} test_fold_string_bind 60 "FoldStringBind.*" "FOLD_TEST_STRING_BIND_CONF=${conf}")
endforeach()

# HA with the log receiver and the log applier as thread groups of the server, on two nodes made of namespaces:
# test_fold_ha.cpp, fold_test_ha.hpp, golden/ha/.
fold_binary(test_fold_ha)
foreach(test StartsReplicatesAndReports ReceiverStopsAndStarts ApplierStopsAndStarts ApplierRestartReadsConf
    ApplyinfoReadsConf ReceiverStartedByHand ApplierStartedByHand ReceiverAttachesToServerInMaintenance
    SlaveServerDiesAndComesBack MasterNodeDiesAndComesBackAsSlave NodeAddressIsTrustedLikeOwnHost)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_ha_${lower} test_fold_ha 60 "FoldHa.${test}")
endforeach()
# the servers boot with a parameter of the server alone that the receiver takes at its default (#713)
fold_item(test_fold_ha_receiverformatscopylog test_fold_ha 60 "FoldHa.ReceiverFormatsCopyLogAsCopylogdb"
  "FOLD_TEST_HA_CONF=log_file_sweep_clean=no")
# the applier applies in parallel (CBRD-27508): one worker is develop's default, four are the sessions a stop and
# the memory limit have to reach
foreach(workers 1 4)
  fold_item(test_fold_ha_applierrestartsaftermemorylimit_w${workers} test_fold_ha 60
    "FoldHa.ApplierRestartsAfterMemoryLimit"
    "FOLD_TEST_HA_HA_CONF=ha_apply_worker_count=${workers},ha_apply_max_mem_size=3")
endforeach()
foreach(test StartsReplicatesAndReports ApplierStopsAndStarts ApplierStartedByHand SlaveServerDiesAndComesBack)
  string(TOLOWER ${test} lower)
  fold_item(test_fold_ha_${lower}_w4 test_fold_ha 60 "FoldHa.${test}" "FOLD_TEST_HA_HA_CONF=ha_apply_worker_count=4")
endforeach()

# HA idle session close on state change (#680, ADR 0096): three nodes in unprivileged namespaces joined by a bridge.
fold_binary(test_fold_ha_idle_close CCI)
fold_item(test_fold_ha_idle_close test_fold_ha_idle_close 60 "FoldHaIdleClose.*")

# Weak class locks on the fastpath (#684): lockdb, DDL wait, timeout, deadlock, escalation, FK, concurrent DML/DDL.
fold_binary(test_fold_class_lock_fp CCI)
fold_item(test_fold_class_lock_fp_ddl test_fold_class_lock_fp 60 "FoldClassLockFp.LockdbAndDdlWait")
fold_item(test_fold_class_lock_fp_deadlock test_fold_class_lock_fp 60 "FoldClassLockFp.TimeoutAndDeadlock")
fold_item(test_fold_class_lock_fp_escalation test_fold_class_lock_fp 60 "FoldClassLockFp.EscalationAndForeignKey")
fold_item(test_fold_class_lock_fp_concurrent test_fold_class_lock_fp 60 "FoldClassLockFp.ConcurrentDmlAgainstRepeatedDdl")

# Request-path parity checks (#683): result pages, scroll, holdable, request buffers, binds, commits, concurrent DDL.
fold_binary(test_fold_request_path)
fold_item(test_fold_request_path_results test_fold_request_path 60 "FoldRequestPath.ResultPagesScrollAndHoldable")
fold_item(test_fold_request_path_buffers test_fold_request_path 60 "FoldRequestPath.BuffersBindsAndRoutineArgs")
fold_item(test_fold_request_path_txddl test_fold_request_path 60 "FoldRequestPath.CommitsAndConcurrentSchemaChanges")

# U4 (#670): no binary/library links or names libcubridcs; legacy CS handshake is refused immediately with -547.
fold_binary(test_fold_no_legacy_cs)
fold_item(test_fold_no_legacy_cs_binaries test_fold_no_legacy_cs 60 "FoldNoLegacyCs.NoBinaryLinksOrNamesLibcubridcs")
fold_item(test_fold_no_legacy_cs_handshake test_fold_no_legacy_cs 60 "FoldNoLegacyCs.LegacyRequestProtocolIsRefused")

# Internal BLOB/CLOB values (CBRD-26929) on fold sessions: test_fold_internal_lob.cpp, java/InternalLob.java. The
# remote items run loaddb and unloaddb as tools of another host.
fold_binary(test_fold_internal_lob)
fold_item(test_fold_internal_lob_jdbc test_fold_internal_lob 60 "FoldInternalLob.JdbcValuesGoUpAndComeBack")
fold_item(test_fold_internal_lob_view test_fold_internal_lob 60 "FoldInternalLob.ViewReaderReadsTheContent")
fold_item(test_fold_internal_lob_csql_file test_fold_internal_lob 60 "FoldInternalLob.CsqlInsertsValuesFromAFile")
fold_item(test_fold_internal_lob_unload_load test_fold_internal_lob 60 "FoldInternalLob.UnloadAndLoadThroughTheSidecar")
fold_item(test_fold_internal_lob_unload_load_remote test_fold_internal_lob 60
  "FoldInternalLob.UnloadAndLoadThroughTheSidecar" "FOLD_TEST_REMOTE=1")
fold_item(test_fold_internal_lob_old_driver test_fold_internal_lob 60 "FoldInternalLob.DriverBelowV13IsRefused")

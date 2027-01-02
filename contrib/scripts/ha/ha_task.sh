#!/bin/bash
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
# ha_task.sh - promote a single database server to an HA master and/or add slaves and replicas to an HA group.
#
# One file, several modes (chosen before anything else runs; each mode runs only its own part and ends):
#   ha_task.sh <action> ...                       the job (actions and options below), on the server the manager is on
#   ha_task.sh --node                             one action on a node, the call on stdin (node mode, below)
#   ha_task.sh --watch [--ssh-config <file> --cp-dir <folder>] -- <job arguments...>
#                                                 runs the job and, however it ends, logs out of the nodes (watch mode)
#   HA_TASK_MODE=askpass ha_task.sh <prompt>      SSH_ASKPASS for the manager's ssh logins (askpass mode)
#   ha_task.sh --interactive [job options]       asks on this terminal and runs the stages as the manager does
#                                                 (interactive mode)
#   ha_task.sh --input-file=<file> [job options] the same, with the answers in a file of "key = value" lines; what
#                                                 the file does not give is asked
#   ha_task.sh --ssh-prepare ... / --ssh-classify ...   host keys and login method of the nodes before the manager's
#                                                 logins, and the code of a failed ssh call (ssh helper modes, below)
#
#   ha_task.sh <action> --job-dir <dir> [--ssh-config <file>] --node-script-sha256 <hex> [--cms-port <n>] [options]
#     action: check_server, check_node, check_options, plan, run (the options below but --abandon-node,
#     --overwrite-changed, --confirm-abandon-unchecked), rollback (only those three), cleanup (none). rollback and
#     cleanup read the job's own options from <job dir>/args (the manager writes it when a plan or run starts) and
#     cleanup the kept folders from its job file. An option another action does not take, or a value that is missing
#     or starts with "-", is refused (invalid_request)
#     --master-host <name>            the HA master's node name (default: this server; on a slave or a replica, the
#                                     master of its heartbeat list); when given it has to be that node
#     --db <db>                       (single server only) a database to put into HA; repeat for more
#     --confirm-master-restart        (single server) the running databases restart
#     --confirm-other-db-restart      (single server) databases staying single but running restart too
#     --confirm-new-node-db-restart   other databases running on a new node restart (they stay single)
#     --new <slave|replica>:<host>:<port>:<user>       a new node; repeat
#     --existing <host>:<port>:<user>                  an existing node of the group; repeat
#     --repl-log-home <path>          new nodes' replication log folder (default: this server's ha_copy_log_base, or
#                                     $CUBRID_DATABASES; it has to be the same as this server's)
#     --backup-path <path>            the backup goes under <path>/ha_add_nodes_backup (default <path>: $CUBRID_DATABASES)
#     --remote-backup-path <path>     the same on the new nodes (default: their $CUBRID_DATABASES)
#     --ha-group <name> --ha-port-id <port>   HA group name (single server; default cubrid) and port (single server:
#                                     the setting, else 59901 without it; a running HA group uses its setting)
#     --auto-rollback                 on failure or cancel, undo what the job changed (off: stop there and report)
#     --rollback-convert              (with an undo) after the promotion, go back to a single server as well
#     --no-start-ha                   prepare the new nodes but do not start HA on them
#     --transfer-limit-mb <n>         send each backup at most <n> MB (MiB) per second (default 16, as the manual's
#                                     scp -l 131072; 0: no limit) to spare the backup source's disk and network
#     --name-resolution <auto|cubrid_hosts>   how CUBRID finds the nodes by name (default auto: cubrid_hosts for a
#                                     single server becoming the master or when a node is already on
#                                     use_user_hosts=yes, else the OS (/etc/hosts, DNS) as before, nothing written;
#                                     cubrid_hosts: the job writes the names to every node's
#                                     $CUBRID/conf/cubrid_hosts.conf and sets use_user_hosts=yes)
#     --node-ip <host>=<ipv4>         the address of a node (the one the manager logged in to); repeat
#     --hosts-entry <name>=<ipv4>     the address of another name the nodes look up; repeat
#     --confirm-full-restart          adding to a running HA group whose nodes take new host names: every node stops
#                                     (heartbeat stop, databases, broker, gateway, cub_master; the manager keeps running) and starts again from the old master
#     --repl-verify-sec <n>           each new node has to apply the master's log up to where it was when the check
#                                     started within <n> seconds (default 300, 30 or more)
#     --no-service-heartbeat          the nodes this job sets up (the promoted server, the new nodes) do not get
#                                     heartbeat in cubrid.conf [service] service= (without it they do)
#     --confirm-old-records-removal   (run) remove what an earlier node of a name being added left on the nodes (its
#                                     log copy folders and applied positions, the plan's old_records), as the manual's
#                                     steps for removing a slave do, before the backup
#     --overwrite-changed             (rollback) put back the copies from before the job also over files that were
#                                     changed after it (changed_after_job); each is kept as <file>.changed.<tag> first
#     --abandon-node <host>           (rollback) a node gone for good: its undo lines are left and listed; repeat
#     --confirm-abandon-unchecked     (rollback) abandon a node even when this server cannot check that it is gone
#     --dba-passwords-fd5             (run) the dba password of each database comes on descriptor 5 from the manager
#     --db-accounts-fd5               (check_server, plan) a database account per database for the primary key check
#                                     comes on descriptor 5 from the manager
#
# Every value is an argument; nothing in this file is meant to be edited. The OS passwords never reach this script:
# the manager logs in to every node first (one ssh ControlMaster per node) and gives the job's ssh settings file
# (--ssh-config); every ssh here goes through those connections with all authentication turned off. The database
# passwords come once through a pipe on descriptor 5, records of NUL-ended fields: "dba" <db> <password> (only to
# remove old_records) and "account" <db> <user> <password> (the primary key check). They stay in this shell's memory
# only; csql gets each at its own prompt (tty_csql).
#
# Work on a node runs the installed copy of this file in node mode: "ssh <node> <$CUBRID>/share/scripts/ha/ha_task.sh --node"
# with the call on stdin; this server runs its own copy the same way. --node-script-sha256 is the manager's reference
# hash of this file (the same file on every node).

# ha_task.sh: the bash entry check
# Only bash runs this file, as a program. This part is plain sh so any shell reads it before the rest: read with "."
# or source, it does nothing and returns; run by sh (bash in posix mode, or another shell), it runs itself again
# with bash; when that cannot be done, it says how to run it and ends with 2
if [ -n "${ZSH_EVAL_CONTEXT:-}" ]; then
  case $ZSH_EVAL_CONTEXT in *:file*) ha_task_src=1 ;; *) ha_task_src=0 ;; esac
elif (return 0 2>/dev/null); then
  # dash also lets a script it runs return: there $0 is this file (its marker line below), when read it is not
  if [ -z "${BASH_VERSION:-}" ] && [ -f "$0" ] && grep -qxF '# ha_task.sh: the bash entry check' "$0" 2>/dev/null; then ha_task_src=0
  else ha_task_src=1
  fi
else ha_task_src=0
fi
if [ "$ha_task_src" = 1 ]; then
  unset ha_task_src
  echo "Run it with bash ha_task.sh or ./ha_task.sh." >&2
  return 2
fi
unset ha_task_src
if [ -z "${BASH_VERSION:-}" ] || case ":${SHELLOPTS:-}:" in *:posix:*) true ;; *) false ;; esac; then
  if [ -z "${HA_TASK_REEXEC:-}" ] && [ -f "$0" ] && command -v bash >/dev/null 2>&1; then
    unset POSIXLY_CORRECT
    HA_TASK_REEXEC=1; export HA_TASK_REEXEC
    exec bash "$0" "$@"
  fi
  echo "Run it with bash ha_task.sh or ./ha_task.sh." >&2
  exit 2
fi
unset HA_TASK_REEXEC
# build identifier: bump the last part whenever this file changes (a node's copy is compared with this server's)
SCRIPT_VERSION=5.0.0-20261231.7
# the interface between the manager and this file (arguments, result files): <major>.<minor>; the manager refuses a
# script whose major differs from its own. The major goes up only when a meaning changes or goes
INTERFACE_VERSION=1.0
if [ "${1:-}" = --interface-version ]; then echo "$INTERFACE_VERSION"; exit 0; fi

# =========================================================================== node mode
# The node side of the job: one action per call on an HA node (or on this server), started by
# "ssh <node> <$CUBRID>/share/scripts/ha/ha_task.sh --node" with the call on stdin (see node_main).
# Each call prints its result between "@@BEGIN" and "@@END <status>", so text from login files does not mix in.
if [ "${1:-}" = --node ]; then
shift
{
# the commands whose output is read here run with English messages: the engine takes its message language from
# CUBRID_MSG_LANG only (en_US is its default); a login file that sets ko_KR would turn changemode's and applyinfo's
# lines into Korean. Only for those reading calls: the processes started here keep the account's own settings
EN=(env CUBRID_MSG_LANG=en_US LANG=C LC_ALL=C)
HERE_FILE=$(readlink -f "$0")
HERE_CUBRID=$(readlink -f "${HERE_FILE%/*}/../../..")
JOB=""

valid_name() { [[ $1 =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,254}$ ]]; }
valid_path() { [[ $1 =~ ^/[A-Za-z0-9._/-]*$ && $1 != *..* && ${#1} -gt 1 ]]; }
one_line() { local s=${1//$'\t'/ }; s=${s//$'\r'/}; printf '%s' "${s//$'\n'/ | }"; }
epoch() { date +%s; }

# start time of a process (field 22 of /proc/<pid>/stat)
proc_start() {
  local s
  s=$(cat "/proc/$1/stat" 2>/dev/null) || return 1
  s=${s##*) }
  set -- $s
  printf '%s' "${20}"
}

# --------------------------------------------------------------------------- node actions

# CUBRID environment for a login shell that is not bash (csh/tcsh keep it in .cshrc)
# The CUBRID environment of the account's login shell (ssh runs a command without the login files: bash keeps the
# environment in .bash_profile, csh/tcsh in .cshrc). $CUBRID must be the installation this file belongs to.
node_env_bootstrap() {
  local sh_ line q='echo "CUBRID=$CUBRID"; echo "CUBRID_DATABASES=$CUBRID_DATABASES"; echo "PATH=$PATH"; echo "LD_LIBRARY_PATH=$LD_LIBRARY_PATH"'
  if [ -z "${CUBRID:-}" ] || [ -z "${CUBRID_DATABASES:-}" ]; then
    sh_=$(getent passwd "$(id -un)" | cut -d: -f7)
    while IFS= read -r line; do
      case $line in
        CUBRID=?*|CUBRID_DATABASES=?*|PATH=?*|LD_LIBRARY_PATH=*) export "${line?}" ;;
      esac
    done < <(case $sh_ in */csh|*/tcsh) "$sh_" -c "$q" ;; *) bash -l -c "$q" ;; esac </dev/null 2>/dev/null)
  fi
  [ -n "${CUBRID:-}" ] || { echo "CUBRID is not set for this account"; return 1; }
  [ "$(readlink -f "$CUBRID")" = "$HERE_CUBRID" ] || { echo "CUBRID=$CUBRID is not the installation of this script ($HERE_CUBRID)"; return 1; }
  # not set for the account: the engine's HA then takes "." (the folder heartbeat start runs in) as the log copy base
  # when ha_copy_log_base is not set either (util_common.c); this script keeps $CUBRID/databases for its own paths
  CUBRID_DATABASES_GIVEN=yes; [ -n "${CUBRID_DATABASES:-}" ] || CUBRID_DATABASES_GIVEN=no
  CUBRID_DATABASES=${CUBRID_DATABASES:-$CUBRID/databases}
  export CUBRID CUBRID_DATABASES
}

own_server_running() {   # own_server_running <db>: this account's cub_server of that database runs
  local f c
  for f in /proc/[0-9]*; do
    [ -O "$f" ] || continue
    c=$(tr '\0' ' ' < "$f/cmdline" 2>/dev/null) || continue
    case " $c" in *"cub_server $1 "*|*"cub_server $1") return 0 ;; esac
  done
  return 1
}
own_proc_running() {   # own_proc_running <program>: a process of this account runs it
  local f c
  for f in /proc/[0-9]*; do
    [ -O "$f" ] || continue
    c=$(tr '\0' ' ' < "$f/cmdline" 2>/dev/null) || continue
    case " $c" in
      " $1 "*|*"/$1 "*) return 0 ;;
    esac
    # copylogdb and applylogdb run as "cub_admin copylogdb ..." (argv0 is cub_admin; under an emulator a path
    # comes first): matched by that pair, not by the bare word (a shell whose command line names it is no process of it)
    case $1 in copylogdb|applylogdb)
      local a=()
      read -ra a <<< "$c"
      # argv0 cub_admin then the name, or the same after one leading program (an emulator such as rosetta)
      { [ "${a[0]##*/}" = cub_admin ] && [ "${a[1]:-}" = "$1" ]; } && return 0
      { [ "${a[1]:-}" != "" ] && [ "${a[1]##*/}" = cub_admin ] && { [ "${a[2]:-}" = "$1" ] || { [ "${a[2]:-}" = cub_admin ] && [ "${a[3]:-}" = "$1" ]; }; }; } && return 0 ;;
    esac
  done
  return 1
}
cub_master_running() { own_proc_running cub_master; }

# key=value of one [section] (last value wins)
conf_get() {
  # as the engine reads it (ini_parse_line): blanks and CRs around a line, a key or a value dropped; section names
  # (but [@<db>]) and keys in any case; a value inside its quotes, or else up to a ';' or '#' comment
  awk -v sec="$2" -v key="$3" '
    function trim(s) { gsub(/^[ \t\r]+|[ \t\r]+$/, "", s); return s }
    function sec_name(s,  c) { s=substr(s, 2); sub(/\].*/, "", s); s=trim(s); c=substr(s, 1, 1)
                               if (c == "@" || c == "%") s=c trim(substr(s, 2)); return c == "@" ? s : tolower(s) }
    BEGIN { want=sec_name(sec); key=tolower(key) }
    { t=trim($0) }
    t == "" || t ~ /^#/ { next }
    t ~ /^\[.*\]$/ { cur=sec_name(t); next }
    cur == want { i=index(t, "="); if (i < 2 || tolower(trim(substr(t, 1, i-1))) != key) next
                  v=trim(substr(t, i+1)); q=substr(v, 1, 1)
                  if ((q == "\"" || q == "\047") && length(v) > 1 && substr(v, 2, 1) != q) { v=substr(v, 2); j=index(v, q); if (j) v=substr(v, 1, j-1) }
                  else { sub(/[;#].*/, "", v); v=trim(v); if (v == "\"\"" || v == "\047\047") v="" }
                  val=trim(v) }
    END { printf "%s", val }' "$1" 2>/dev/null
}

# all key=value pairs of one section, "key<TAB>value" lines
conf_pairs() {
  # read as conf_get reads a value (as the engine does); keys in lower case, in the order they first come
  awk -v sec="$2" '
    function trim(s) { gsub(/^[ \t\r]+|[ \t\r]+$/, "", s); return s }
    function sec_name(s,  c) { s=substr(s, 2); sub(/\].*/, "", s); s=trim(s); c=substr(s, 1, 1)
                               if (c == "@" || c == "%") s=c trim(substr(s, 2)); return c == "@" ? s : tolower(s) }
    BEGIN { want=sec_name(sec) }
    { t=trim($0) }
    t == "" || t ~ /^#/ { next }
    t ~ /^\[.*\]$/ { cur=sec_name(t); next }
    cur == want { i=index(t, "="); if (i < 2) next; k=tolower(trim(substr(t, 1, i-1)))
                  v=trim(substr(t, i+1)); q=substr(v, 1, 1)
                  if ((q == "\"" || q == "\047") && length(v) > 1 && substr(v, 2, 1) != q) { v=substr(v, 2); j=index(v, q); if (j) v=substr(v, 1, j-1) }
                  else { sub(/[;#].*/, "", v); v=trim(v); if (v == "\"\"" || v == "\047\047") v="" }
                  if (!(k in seen)) order[++n]=k; seen[k]=trim(v) }
    END { for (j=1; j<=n; j++) printf "%s\t%s\n", order[j], seen[order[j]] }' "$1" 2>/dev/null
}

# an ha_mode value as the engine takes it (ha_mode_words in any case, else a number 0-5): off, on (fail-back, role-change,
# 3, 4) or replica (5); empty when not set or not a value the engine takes
ha_mode_norm() {
  case ${1,,} in
    off|no|n|0|false) printf off ;;
    yes|y|1|true|on|fail-back|role-change|3|4) printf on ;;
    r|repl|replica|2|5) printf replica ;;
  esac
}
# the ha_mode cubrid_ha.conf sets for this host: [%<host>|*], then [%<host>|<user>] (read by the engine after its
# [common] while HA stays on; the engine takes the user from getlogin, here the account)
ha_host_mode() {
  local f="$CUBRID/conf/cubrid_ha.conf" h m="" v
  h=$(uname -n 2>/dev/null) && [ -n "$h" ] || return 0
  v=$(conf_get "$f" "[%$h|*]" ha_mode); [ -z "$v" ] || m=$v
  v=$(conf_get "$f" "[%$h|$(id -un)]" ha_mode); [ -z "$v" ] || m=$v
  printf '%s' "$m"
}
# ha_mode as the engine takes it (sysprm_load_and_init_internal), as off, on or replica (ha_mode_norm): cubrid.conf's
# ([@<db>] first, when a database is given); when that turns HA on, cubrid_ha.conf is read after it, and its ha_mode
# wins: [common], then the sections of this host while HA stays on
ha_mode_of() {
  local m="" v
  [ -n "${1:-}" ] && m=$(conf_get "$CUBRID/conf/cubrid.conf" "[@$1]" ha_mode)
  [ -n "$m" ] || m=$(conf_get "$CUBRID/conf/cubrid.conf" "[common]" ha_mode)
  m=$(ha_mode_norm "$m")
  if [ "$m" = on ] || [ "$m" = replica ]; then
    v=$(conf_get "$CUBRID/conf/cubrid_ha.conf" "[common]" ha_mode); [ -z "$v" ] || m=$(ha_mode_norm "$v")
    if [ "$m" = on ] || [ "$m" = replica ]; then v=$(ha_host_mode); [ -z "$v" ] || m=$(ha_mode_norm "$v"); fi
  fi
  printf '%s' "$m"
}

# keep path.bak.<tag> (or an empty path.new.<tag> marker when there was no file), then write the new content.
# The undo looks at which of the two exists.
backup_once() {
  local path=$1 tag=$2
  if [ -e "$path.bak.$tag" ] || [ -e "$path.new.$tag" ]; then return 0; fi
  if [ -e "$path" ]; then cp -p "$path" "$path.bak.$tag" || return 1
  else : > "$path.new.$tag" || return 1
  fi
}

replace_file() {   # replace_file <path> <tmp> : atomic, keeps the mode of the old file
  [ -e "$1" ] && chmod --reference="$1" "$2" 2>/dev/null
  mv -f "$2" "$1"
}

# node conf_edit <file> <tag> <section> <key> <value> [<section> <key> <value> ...]
# Sections and keys found as conf_get reads them (as the engine does: any case, blanks and CRs around them dropped). Every
# line of an edited key goes, in every copy of its section, and its new line takes the place of the first one (or ends
# the first copy of the section, or a new section at the end): the only line of that key, so the value the engine reads.
# The new file is read back (conf_get) before it takes the old one's place
node_conf_edit() {
  local file=$1 tag=$2 edits="" tmp s k v
  shift 2
  while [ $# -ge 3 ]; do edits+="$1"$'\t'"$2"$'\t'"$3"$'\n'; shift 3; done
  backup_once "$file" "$tag" || { echo "cannot keep a copy of $file"; return 1; }
  tmp="$file.tmp.$tag"
  [ -e "$file" ] || : > "$file"
  EDITS=$edits awk '
    function trim(s) { gsub(/^[ \t\r]+|[ \t\r]+$/, "", s); return s }
    function sec_name(s,  c) { s=substr(s, 2); sub(/\].*/, "", s); s=trim(s); c=substr(s, 1, 1)
                               if (c == "@" || c == "%") s=c trim(substr(s, 2)); return c == "@" ? s : tolower(s) }
    BEGIN { n=split(ENVIRON["EDITS"], E, "\n"); m=0
            for (i=1; i<=n; i++) { if (E[i] == "") continue; split(E[i], f, "\t"); m++
                                   sec[m]=f[1]; sn[m]=sec_name(f[1]); key[m]=f[2]; kn[m]=tolower(f[2]); val[m]=f[3] } }
    function flush(s,   i) { for (i=1; i<=m; i++) if (sn[i] == s && !done[i]) { print key[i] "=" val[i]; done[i]=1 } }
    { line=$0; t=trim(line) }
    t ~ /^\[.*\]$/ { if (have) flush(cur); cur=sec_name(t); have=1; seen[cur]=1; print line; next }
    have && t !~ /^#/ && index(t, "=") > 1 {
      k=tolower(trim(substr(t, 1, index(t, "=")-1))); hit=0
      for (i=1; i<=m; i++) if (sn[i] == cur && kn[i] == k) { if (!done[i]) { print key[i] "=" val[i]; done[i]=1 }; hit=1 }
      if (hit) next
    }
    { print line }
    END { if (have) flush(cur)
          for (i=1; i<=m; i++) if (!done[i]) { if (!(sn[i] in seen)) { print ""; print sec[i]; seen[sn[i]]=1 } flush(sn[i]) } }
  ' "$file" > "$tmp" || { rm -f "$tmp"; echo "cannot write $tmp"; return 1; }
  while IFS=$'\t' read -r s k v; do
    [ -n "$k" ] || continue
    [ "$(conf_get "$tmp" "$s" "$k")" = "$v" ] || { rm -f "$tmp"; echo "$file would not read back with $k=$v in $s"; return 1; }
  done <<< "$edits"
  replace_file "$file" "$tmp"
}

# node dbtxt_put <tag> <db> <vol> <hosts> <log> [<lob>] : the databases.txt line of <db>
node_dbtxt_put() {
  local tag=$1 db=$2 line file="$CUBRID_DATABASES/databases.txt" tmp
  line="$2 $3 $4 $5${6:+ $6}"
  backup_once "$file" "$tag" || return 1
  tmp="$file.tmp.$tag"
  [ -e "$file" ] || : > "$file"
  awk -v db="$db" -v line="$line" '
    { split($0, f, /[ \t]+/); t=$0; sub(/^[ \t]+/, "", t); split(t, g, /[ \t]+/) }
    g[1] == db && t !~ /^#/ { if (!done) print line; done=1; next }
    { print }
    END { if (!done) print line }' "$file" > "$tmp" && replace_file "$file" "$tmp"
}

# node dbtxt_add_hosts <tag> <host,host> <db> [<db> ...] : add hosts to the db-host field (end of the list)
node_dbtxt_add_hosts() {
  local tag=$1 hosts=$2 file="$CUBRID_DATABASES/databases.txt" tmp dbs
  shift 2
  dbs=" $* "
  backup_once "$file" "$tag" || return 1
  tmp="$file.tmp.$tag"
  awk -v dbs="$dbs" -v add="$hosts" '
    { t=$0; sub(/^[ \t]+/, "", t); n=split(t, g, /[ \t]+/) }
    t !~ /^#/ && n >= 4 && index(dbs, " " g[1] " ") > 0 {
      split(g[3], h, ":"); for (k in h) have[h[k]]=1; out=g[3]
      na=split(add, a, ","); for (k=1; k<=na; k++) if (!(a[k] in have)) out=out ":" a[k]
      delete have; g[3]=out; s=g[1]; for (k=2; k<=n; k++) s=s " " g[k]; print s; next }
    { print }' "$file" > "$tmp" && replace_file "$file" "$tmp"
}

# node undo_file <path> <tag> [<keep tag>] : the copy back, or the file removed when there was none. With a keep tag
# the file as it is now is kept first as <path>.changed.<keep tag> ("KEPT <that path>"): it was changed after the job
node_undo_file() {
  local path=$1 tag=$2 keep=${3:-}
  if [ -n "$keep" ] && [ -e "$path" ] && { [ -e "$path.bak.$tag" ] || [ -e "$path.new.$tag" ]; }; then
    cp -p "$path" "$path.changed.$keep" || { echo "cannot keep $path as $path.changed.$keep"; return 1; }
    echo "KEPT $path.changed.$keep"
  fi
  if [ -e "$path.bak.$tag" ]; then mv -f "$path.bak.$tag" "$path" && echo "restored $path"
  elif [ -e "$path.new.$tag" ]; then rm -f "$path" "$path.new.$tag" && echo "removed $path (it did not exist)"
  else echo "nothing to undo for $path"
  fi
}

# ---- U07: the HA ports between the nodes, tried before the job changes anything
# a python found on the node (the listener); empty when none
py_tool() { local c; for c in python3 /usr/libexec/platform-python python python2; do command -v "$c" >/dev/null 2>&1 && { command -v "$c"; return 0; }; done; return 1; }
port_files() { printf '%s/tmp/ha_port_listen.%s' "$CUBRID" "$1"; }
# node port_listen <tag> <tcp port|-> <udp port> <seconds>: a listener in the background for at most <seconds>: accepts
# TCP connections on the port (unless something listens there already: "TCP_BUSY", then that one answers) and keeps
# each UDP datagram's text. "LISTEN <pid>", or "LISTEN_NONE <why>" (no python, or the UDP port is taken)
node_port_listen() {
  local tag=$1 tp=$2 up=$3 secs=$4 py f st
  f=$(port_files "$tag")
  py=$(py_tool) || { echo "LISTEN_NONE no python on this node"; return 0; }
  rm -f "$f.out" "$f.pid"
  setsid "$py" -c '
import socket, select, sys, time
tp, up, secs, out = sys.argv[1], int(sys.argv[2]), float(sys.argv[3]), sys.argv[4]
f = open(out, "a")
def w(s):
    f.write(s + "\n"); f.flush()
ss = []
if tp != "-":
    try:
        t = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        t.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        t.bind(("", int(tp))); t.listen(16); ss.append(t)
    except Exception as e:
        w("TCP_BUSY %s" % e)
try:
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); u.bind(("", up)); ss.append(u)
except Exception as e:
    w("UDP_BUSY %s" % e)
w("READY")
end = time.time() + secs
while ss and time.time() < end:
    for s in select.select(ss, [], [], 0.5)[0]:
        if s.type == socket.SOCK_STREAM:
            c, a = s.accept(); c.close()
        else:
            d, a = s.recvfrom(256); w("GOT %s" % d.decode("ascii", "replace").strip())
w("END")
' "$tp" "$up" "$secs" "$f.out" </dev/null >/dev/null 2>&1 &
  echo $! > "$f.pid"
  for st in 1 2 3 4 5 6 7 8 9 10; do grep -q '^READY' "$f.out" 2>/dev/null && break; sleep 0.3; done
  grep '_BUSY' "$f.out" 2>/dev/null
  if grep -q '^UDP_BUSY' "$f.out" 2>/dev/null || ! grep -q '^READY' "$f.out" 2>/dev/null; then
    echo "LISTEN_NONE the UDP port $up cannot be listened on"; node_port_listen_end "$tag" >/dev/null; return 0
  fi
  echo "LISTEN $(cat "$f.pid")"
}
# node port_listen_end <tag>: stops the listener: the datagrams it got ("GOT <text>"), then "STOPPED yes|no"
node_port_listen_end() {
  local f pid
  f=$(port_files "$1")
  pid=$(cat "$f.pid" 2>/dev/null)
  if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then kill "$pid" 2>/dev/null; sleep 0.3; kill -0 "$pid" 2>/dev/null && kill -9 "$pid" 2>/dev/null; sleep 0.2; fi
  grep '^GOT ' "$f.out" 2>/dev/null
  if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then echo "STOPPED no (pid $pid)"; return 1; fi
  rm -f "$f.out" "$f.pid"
  echo "STOPPED yes"
}
# node port_probe <host> <tcp port|-> <udp port|-> <text>: "TCP ok" or "TCP fail <why>" (a connection in 5 s); the
# UDP datagram <text> sent 3 times ("UDP sent": no answer comes back, the listener there says whether it came)
node_port_probe() {
  local h=$1 tp=$2 up=$3 txt=$4 out i
  if [ "$tp" != - ]; then
    # the shell's error text ("Connection refused") in English (LC_ALL=C)
    if out=$(LC_ALL=C LANG=C timeout 5 bash -c 'exec 3<>"/dev/tcp/$0/$1"' "$h" "$tp" 2>&1); then echo "TCP ok"
    else echo "TCP fail ${out:-no connection in 5 s}" | tr '\n' ' '; echo; fi
  fi
  if [ "$up" != - ]; then
    for i in 1 2 3; do timeout 3 bash -c 'printf "%s\n" "$2" > "/dev/udp/$0/$1"' "$h" "$up" "$txt" 2>/dev/null; sleep 0.2; done
    echo "UDP sent"
  fi
}

# node sa_utils <db>... (M11): this account's utilities in stand-alone mode (-S, --SA-mode, restoredb) on one of those
# databases: "SA <db> <pid> <command line>"
node_sa_utils() {
  local f c db tok sa want=" $* "
  for f in /proc/[0-9]*; do
    [ -O "$f" ] || continue
    case ${f#/proc/} in "$$"|"$PPID"|"$BASHPID") continue ;; esac
    c=$(tr '\0' ' ' < "$f/cmdline" 2>/dev/null) || continue
    case " $c" in *" cub_admin "*|*"/cub_admin "*|" cubrid "*|*"/cubrid "*|" csql "*|*"/csql "*|*"/cub_admin"|*" cub_admin") ;; *) continue ;; esac
    sa=0
    case " $c " in *" -S "*|*" --SA-mode "*|*" restoredb "*) sa=1 ;; esac
    [ $sa = 1 ] || continue
    for tok in $c; do
      db=${tok%%@*}
      [[ $want == *" $db "* ]] && { echo "SA $db ${f#/proc/} $(printf '%s' "$c" | cut -c1-200)"; break; }
    done
  done
  return 0
}

# node sha_files <path>... : "SHA <sha256> <path>", or "SHA - <path>" when it is not there
node_sha_files() {
  local p
  for p in "$@"; do
    if [ -f "$p" ]; then echo "SHA $(sha256sum "$p" | cut -d' ' -f1) $p"; else echo "SHA - $p"; fi
  done
}

# node undo_sha <path> <tag> [<path> <tag>]... : "SHA <sha256 or -> <yes|no: a copy to put back> <path>"
node_undo_sha() {
  local sum b
  while [ $# -ge 2 ]; do
    if [ -f "$1" ]; then sum=$(sha256sum "$1" | cut -d' ' -f1); else sum=-; fi
    if [ -e "$1.bak.$2" ] || [ -e "$1.new.$2" ]; then b=yes; else b=no; fi
    echo "SHA $sum $b $1"
    shift 2
  done
}

node_info() {
  local sh_ rel
  sh_=$(getent passwd "$(id -un)" | cut -d: -f7)
  echo "HOSTNAME=$(uname -n)"
  echo "LOGIN_SHELL=$sh_"
  echo "CUBRID=${CUBRID:-}"
  echo "CUBRID_DATABASES=${CUBRID_DATABASES:-}"
  echo "CUBRID_DATABASES_GIVEN=${CUBRID_DATABASES_GIVEN:-yes}"
  echo "ACCOUNT=$(id -un)"
  echo "HOME_DIR=${HOME:-}"
  rel=$("$CUBRID/bin/cubrid_rel" 2>/dev/null </dev/null | grep -m1 CUBRID)
  echo "REL=$rel"
  echo "VERSION=$(printf '%s' "$rel" | sed -n 's/.*(\([0-9][0-9.]*\)[-)].*/\1/p')"
  echo "HA_MODE=$(ha_mode_of)"
  local f="$CUBRID/conf/cubrid_ha.conf"
  echo "HA_CONF_MODE=$(conf_get "$f" "[common]" ha_mode)"
  echo "HA_HOST_MODE=$(ha_host_mode)"
  echo "HA_NODE_LIST=$(conf_get "$f" "[common]" ha_node_list)"
  echo "HA_REPLICA_LIST=$(conf_get "$f" "[common]" ha_replica_list)"
  echo "HA_DB_LIST=$(conf_get "$f" "[common]" ha_db_list)"
  echo "HA_SYNC=$(conf_get "$f" "[common]" ha_copy_sync_mode)"
  echo "HA_COPY_LOG_BASE=$(conf_get "$f" "[common]" ha_copy_log_base)"
  if cub_master_running; then echo "CUB_MASTER=yes"; else echo "CUB_MASTER=no"; fi
  if own_proc_running cub_broker; then echo "BROKER=yes"; else echo "BROKER=no"; fi
  if own_proc_running cub_manager; then echo "MANAGER=yes"; else echo "MANAGER=no"; fi
  if own_proc_running cub_gateway; then echo "GATEWAY=yes"; else echo "GATEWAY=no"; fi
  echo "SERVICE=$(conf_get "$CUBRID/conf/cubrid.conf" "[service]" service)"
  # M12: a status that fails is not "no server runs" (cub_master down is: it says so)
  local ss ssrc
  ss=$("${EN[@]}" cubrid server status 2>&1 </dev/null); ssrc=$?
  echo "SERVERS=$(printf '%s\n' "$ss" | awk '$1 == "Server" || $1 == "HA-Server" { print $2 }' | tr '\n' ' ')"
  if [ $ssrc -ne 0 ] && [[ $ss != *"is not running"* ]]; then echo "SERVERS_ERROR=exit $ssrc: $(printf '%s\n' "$ss" | grep -v '^@' | tail -1 | cut -c1-200)"; fi
  echo "DBTXT=$(awk '$1 !~ /^#/ && NF >= 4 { print $1 }' "$CUBRID_DATABASES/databases.txt" 2>/dev/null | tr '\n' ' ')"
  # name:volume:log of every registered database (S2 refuses paths that overlap another database's)
  echo "DBPATHS=$(awk '$1 !~ /^#/ && NF >= 4 { print $1 ":" $2 ":" $4 }' "$CUBRID_DATABASES/databases.txt" 2>/dev/null | tr '\n' ' ')"
  hb_on; case $? in 0) echo "HEARTBEAT=yes" ;; 2) echo "HEARTBEAT=unknown" ;; *) echo "HEARTBEAT=no" ;; esac
  echo "CUBRID_PORT_ID=$(conf_get "$CUBRID/conf/cubrid.conf" "[common]" cubrid_port_id)"
  # the login shell's environment: the CUBRID processes started from that shell run with it (compared between
  # nodes, the manual asks them to be the same); env, not echo, so an unset variable is no error in csh
  local e
  while IFS= read -r e; do
    case $e in PATH=*|LD_LIBRARY_PATH=*|CUBRID_TMP=*|TMPDIR=*) echo "ENV_$e" ;; esac
  done < <(case $sh_ in */csh|*/tcsh) "$sh_" -c env ;; *) bash -l -c env ;; esac </dev/null 2>/dev/null)
  # every [common] value of cubrid_ha.conf (compared between the existing nodes)
  local k v
  while IFS=$'\t' read -r k v; do [ -n "$k" ] && echo "HA_PARAM=$k=$v"; done < <(conf_pairs "$f" "[common]")
  # name resolution: use_user_hosts of cubrid.conf [common], the lines of cubrid_hosts.conf, and the names this
  # node's CUBRID looks up besides the HA nodes (databases.txt hosts, brokers' PREFERRED_HOSTS, ha_tcp_ping_hosts)
  echo "USE_USER_HOSTS=$(conf_get "$CUBRID/conf/cubrid.conf" "[common]" use_user_hosts)"
  if [ -f "$CUBRID/conf/cubrid_hosts.conf" ]; then
    echo "HOSTS_FILE=yes"
    sed 's/#.*//' "$CUBRID/conf/cubrid_hosts.conf" | awk 'NF >= 2 { print "HOSTS_LINE=" $1 " " $2 }'
  else
    echo "HOSTS_FILE=no"
  fi
  awk '$1 !~ /^#/ && NF >= 4 { print "DBHOST=" $1 ":" $3 }' "$CUBRID_DATABASES/databases.txt" 2>/dev/null
  echo "PREFERRED=$(sed 's/#.*//' "$CUBRID/conf/cubrid_broker.conf" 2>/dev/null | awk -F= 'toupper($1) ~ /^[ \t]*PREFERRED_HOSTS[ \t]*$/ { v = $2; gsub(/[ \t]/, "", v); gsub(/[:,]/, " ", v); print v }' | tr '\n' ' ')"
  echo "TCP_PING=$(conf_get "$f" "[common]" ha_tcp_ping_hosts | tr ':,' '  ')"
}

# getent_ips <name>... : "IP <name> <first IPv4 the OS gives, or ->" (cubrid_hosts.conf takes IPv4 only)
node_getent_ips() {
  local n ip
  for n in "$@"; do
    ip=$(getent ahostsv4 "$n" 2>/dev/null | awk '{ print $1; exit }')
    echo "IP $n ${ip:--}"
  done
}

# hosts_check <file>: the rules the engine checks a cubrid_hosts.conf by when use_user_hosts=yes (host_lookup.c
# handle_uhost_conf): after '#' nothing counts; each other line is an IPv4 address and one host name (letters,
# digits, '-' and '.', labels up to 63, up to 255, not an address); a line over 511 characters is cut by the
# reader; at least one line; up to 256 entries are kept; a name or an address already given is ignored (the first
# wins), so two names on one address or two addresses for one name are refused here. localhost and, given as the
# second argument, this server's own host name have to be there (`cubrid broker start` fails without its own name;
# the cubrid commands reach cub_master through localhost). Prints what is wrong.
hosts_check() {
  awk -v self="${2:-}" '
    function ipv4(s,   p, n, i) { n = split(s, p, "."); if (n != 4) return 0
      for (i = 1; i <= 4; i++) if (p[i] !~ /^[0-9]+$/ || p[i] + 0 > 255 || length(p[i]) > 3) return 0; return 1 }
    function fqdn(s,   l, n, i) { if (s == "" || length(s) > 255 || ipv4(s)) return 0
      n = split(s, l, "."); for (i = 1; i <= n; i++) if (l[i] !~ /^[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?$/ || length(l[i]) > 63) return 0
      return 1 }
    { if (length($0) > 511) { print "line " NR " is longer than 511 characters"; bad = 1; next }
      t = $0; sub(/#.*/, "", t); gsub(/^[ \t]+|[ \t]+$/, "", t); if (t == "") next
      n = split(t, f, /[ \t]+/); cnt++
      if (n != 2) { print "line " NR ": one address and one name"; bad = 1; next }
      if (!ipv4(f[1])) { print "line " NR ": " f[1] " is not an IPv4 address"; bad = 1; next }
      if (!fqdn(f[2])) { print "line " NR ": " f[2] " is not a host name"; bad = 1; next }
      u = toupper(f[2])
      if (u in name) { print "line " NR ": " f[2] " is given twice"; bad = 1; next }
      if (f[1] in addr) { print "line " NR ": " f[1] " is already " addr[f[1]]; bad = 1; next }
      name[u] = f[1]; addr[f[1]] = f[2] }
    END { if (cnt == 0) { print "no entry"; bad = 1 } if (cnt > 256) { print cnt " entries, more than 256"; bad = 1 }
          if (!("LOCALHOST" in name)) { print "no localhost entry"; bad = 1 }
          if (self != "" && !(toupper(self) in name)) { print "no entry for this server'"'"'s own name " self; bad = 1 }
          exit bad }' "$1"
}

# hosts_write <tag> <peer or -> <name=ip>... : add the entries to cubrid_hosts.conf (the lines there stay; a name
# already there with another address, or an address of another name, is refused), check it by the engine's rules,
# then set use_user_hosts=yes in cubrid.conf [common] last. Both files are kept (.bak.<tag>) first. Then a new
# CUBRID process must read them: `cubrid heartbeat status` (the settings and localhost) and, with a peer,
# `cubrid heartbeat status -h <peer>` (the peer's name; the peer's cub_master has to run). If that fails, both files
# go back to what they were before this call (other changes of the same step stay; the step's undo takes them).
# "ADDED <names>", "WAS <use_user_hosts before>", "MASTER <yes|no>" (a cub_master runs on the old content),
# "BROKER <yes|no>" (a broker runs: its CAS keep the old lookups). The test: `heartbeat status` catches a bad file and
# a missing localhost; only `status -h <peer>` catches a missing peer name.
node_hosts_write() {
  local tag=$1 peer=$2 f="$CUBRID/conf/cubrid_hosts.conf" c="$CUBRID/conf/cubrid.conf" e n ip tmp cur added="" out was had=0
  shift 2
  was=$(conf_get "$c" "[common]" use_user_hosts)
  backup_once "$f" "$tag" && backup_once "$c" "$tag" || { echo "cannot keep copies of $f and $c"; return 1; }
  if [ -f "$f" ]; then cp -p "$f" "$f.pre.$tag" || return 1; had=1; fi
  cp -p "$c" "$c.pre.$tag" || return 1
  tmp="$f.tmp.$tag"
  if [ -f "$f" ]; then cat "$f" > "$tmp" || return 1; else : > "$tmp" || return 1; fi
  for e in "$@"; do
    n=${e%%=*} ip=${e#*=}
    cur=$(sed 's/#.*//' "$tmp" | awk -v n="$n" 'NF >= 2 && toupper($2) == toupper(n) { print $1; exit }')
    if [ -n "$cur" ]; then
      [ "$cur" = "$ip" ] && continue
      echo "CONFLICT $n is $cur in $f, the job has $ip"; rm -f "$tmp" "$f.pre.$tag" "$c.pre.$tag"; return 5
    fi
    cur=$(sed 's/#.*//' "$tmp" | awk -v a="$ip" 'NF >= 2 && $1 == a { print $2; exit }')
    [ -z "$cur" ] || { echo "CONFLICT $ip is $cur in $f, the job gives it to $n too"; rm -f "$tmp" "$f.pre.$tag" "$c.pre.$tag"; return 5; }
    printf '%s\t%s\n' "$ip" "$n" >> "$tmp" || { rm -f "$tmp"; return 1; }
    added+="$n,"
  done
  out=$(hosts_check "$tmp" "$(uname -n)") || { echo "INVALID $(one_line "$out")"; rm -f "$tmp" "$f.pre.$tag" "$c.pre.$tag"; return 6; }
  replace_file "$f" "$tmp" || return 1
  node_conf_edit "$c" "$tag" "[common]" use_user_hosts yes >/dev/null || { echo "cannot set use_user_hosts in $c"; return 1; }
  echo "ADDED ${added%,}"
  echo "WAS ${was:-no}"
  if cub_master_running; then echo "MASTER yes"; else echo "MASTER no"; fi
  # a broker keeps its CAS's lookups until `cubrid broker restart` (reset is not enough; a new CAS reads the new file)
  if own_proc_running cub_broker; then echo "BROKER yes"; else echo "BROKER no"; fi
  # a new process reads both now: it has to start, find localhost and (with a peer) the peer
  local hrc prc why=""
  out=$(timeout 30 "${EN[@]}" cubrid heartbeat status 2>&1 </dev/null); hrc=$?
  if [[ $out == *"Could not load"* || $out == *"Invalid IP or Hostname"* ]]; then why="settings: $(one_line "$out" | cut -c1-200)"
  elif cub_master_running && [[ $out == *"master is not running"* ]]; then why="localhost does not reach this server's cub_master"
  # the exit status too: a failure worded otherwise (another version, a timeout) is a failure (cub_master down here is
  # no failure of the files: nothing answers then)
  elif [ $hrc -ne 0 ] && cub_master_running && [[ $out != *"not configured for HA"* ]]; then why="heartbeat status ended with $hrc: $(one_line "$out" | cut -c1-200)"
  elif [[ $out == *"not configured for HA"* ]]; then
    # the settings loaded, but heartbeat answers nothing more without ha_mode: the peer is not tried
    rm -f "$f.pre.$tag" "$c.pre.$tag"
    echo "PRETEST settings_only (ha_mode is not on here)"
    return 0
  elif [ "$peer" != - ]; then
    out=$(timeout 30 "${EN[@]}" cubrid heartbeat status -h "$peer" 2>&1 </dev/null); prc=$?
    [[ $out == *"Could not connect"* || $out == *"Could not load"* ]] && why="$peer: $(one_line "$out" | cut -c1-200)"
    [ -z "$why" ] && [ $prc -ne 0 ] && why="$peer: heartbeat status -h ended with $prc: $(one_line "$out" | cut -c1-200)"
  fi
  if [ -n "$why" ]; then
    if [ $had = 1 ]; then mv -f "$f.pre.$tag" "$f"; else rm -f "$f"; fi
    mv -f "$c.pre.$tag" "$c"
    echo "PRETEST_FAILED $why (both files put back)"
    return 7
  fi
  rm -f "$f.pre.$tag" "$c.pre.$tag"
  echo "PRETEST ok"
}

# archive_info <db>... : per database (on the master) the archive removal settings the server runs with ([@db]
# over [common]; defaults: log_max_archives INT_MAX = none removed, force_remove_log_archives yes) and its archive
# files <db>_lgar<n> in the log folder: "ARV <db> <force> <max> <count> <first n> <last n> <per hour>" (per hour:
# archives made per hour over the newest ten, empty with fewer than two)
node_archive_info() {
  local db c force max logd n first last files=() t0 t1 per
  c="$CUBRID/conf/cubrid.conf"
  for db in "$@"; do
    force=$(conf_get "$c" "[@$db]" force_remove_log_archives); [ -n "$force" ] || force=$(conf_get "$c" "[common]" force_remove_log_archives)
    max=$(conf_get "$c" "[@$db]" log_max_archives); [ -n "$max" ] || max=$(conf_get "$c" "[common]" log_max_archives)
    case ${force:-yes} in no|NO|n|N|false|FALSE|0|off|OFF) force=no ;; *) force=yes ;; esac
    [[ ${max:-} =~ ^[0-9]+$ ]] || max=2147483647
    logd=$(db_field "$db" 4)
    files=()
    if [ -n "$logd" ]; then
      for n in "$logd/${db}_lgar"[0-9]*; do [ -f "$n" ] && files+=("$n"); done
    fi
    first="" last="" per=""
    if [ ${#files[@]} -gt 0 ]; then
      first=$(printf '%s\n' "${files[@]}" | sed "s|.*_lgar||" | sort -n | head -1)
      last=$(printf '%s\n' "${files[@]}" | sed "s|.*_lgar||" | sort -n | tail -1)
      if [ ${#files[@]} -ge 2 ]; then
        read -r t0 t1 n <<< "$(stat -c %Y "${files[@]}" | sort -n | tail -10 | awk 'NR == 1 { a = $1 } { b = $1; k++ } END { print a, b, k }')"
        [ "$t1" -gt "$t0" ] && per=$(( (n - 1) * 3600 / (t1 - t0) ))
      fi
    fi
    echo "ARV $db $force $max ${#files[@]} ${first:--} ${last:--} ${per:--}"
  done
}

# used_bytes <db>... : "USED <db> <bytes>" of the permanent data pages in use (cubrid spacedb, client mode; "-" when
# it cannot be read, e.g. the database does not run). A backup holds these pages at most; often fewer.
node_used_bytes() {
  local db out ps pages
  for db in "$@"; do
    out=$(timeout 60 "${EN[@]}" cubrid spacedb -s --size-unit=PAGE "$db@localhost" 2>/dev/null </dev/null)
    ps=$(printf '%s\n' "$out" | sed -n 's/.*with pagesize \([0-9.]*\)K.*/\1/p' | head -1)
    pages=$(printf '%s\n' "$out" | awk '$1 == "PERMANENT" && $2 == "PERMANENT" && $3 == "DATA" { print $5; exit }')
    if [[ $ps =~ ^[0-9]+(\.[0-9]+)?$ && $pages =~ ^[0-9]+$ ]]; then
      echo "USED $db $(awk -v p="$pages" -v s="$ps" 'BEGIN { printf "%.0f", p * s * 1024 }')"
    else
      echo "USED $db -"
    fi
  done
}

# the nearest folder of a path that exists (the path itself when it exists)
existing_ancestor() { local p=$1; while [ ! -e "$p" ] && [ "$p" != / ]; do p=$(dirname "$p"); done; printf '%s' "$p"; }

node_writable() {   # node writable <path>... : "OK <path> <free bytes> <its filesystem's mount point>" or "NO <path> <folder that is not writable>"
  local p a
  for p in "$@"; do
    a=$(existing_ancestor "$p")
    if [ -d "$a" ] && [ -w "$a" ]; then echo "OK $p $(df -Pk "$a" 2>/dev/null | awk 'NR == 2 { print $4 * 1024, $6 }')"
    else echo "NO $p $a"
    fi
  done
}

node_resolve() {   # node resolve <name>... : prints the names that do not resolve
  local n bad=""
  for n in "$@"; do getent hosts "$n" >/dev/null 2>&1 || bad+=" $n"; done
  echo "UNRESOLVED=${bad# }"
}

node_free_bytes() { df -Pk "$(existing_ancestor "$1")" 2>/dev/null | awk 'NR == 2 { print $4 * 1024 }'; }

node_mode() {   # node mode <db>... : "<db> <active|standby|...>"
  local db out t0
  for db in "$@"; do
    t0=$SECONDS
    # a server that is busy can keep changemode waiting; the caller asks again
    out=$(timeout 20 "${EN[@]}" cubrid changemode "$db@localhost" 2>&1 </dev/null)
    [ $(( SECONDS - t0 )) -ge 5 ] && echo "# changemode $db took $(( SECONDS - t0 )) s"
    case $out in
      *"is active"*) echo "$db active" ;;
      *"is standby"*) echo "$db standby" ;;
      *"to-be-active"*) echo "$db to-be-active" ;;
      *"to-be-standby"*) echo "$db to-be-standby" ;;
      *"not configured for HA"*) echo "$db not_ha" ;;
      *) echo "$db unknown $(one_line "$out")" ;;
    esac
  done
}

# long-lived processes are started detached from everything this script holds open
# close_fds: closes every descriptor above 2 of the calling shell. sshd on some hosts gives the session a copy of its
# stderr as descriptor 6 (Rocky Linux 8 hosts here; not the test containers): a daemon that keeps it holds the ssh
# session open, and the call never returns although its command ended (N24: heartbeat start on an existing node,
# no answer after 600 s)
close_fds() {
  local f n
  for f in /proc/$BASHPID/fd/*; do
    n=${f##*/}
    [[ $n =~ ^[0-9]+$ ]] && [ "$n" -gt 2 ] && eval "exec $n>&-" 2>/dev/null
  done
  return 0
}

node_detached() {   # node detached <command...>
  local out rc
  out=$(mktemp) || return 1
  # its own session, no descriptor of this call left to the daemons it starts (see close_fds)
  ( close_fds; exec setsid "$@" ) </dev/null >"$out" 2>&1
  rc=$?
  cat "$out"
  rm -f "$out"
  return $rc
}


node_server_start() { local db rc=0; for db in "$@"; do node_detached cubrid server start "$db" || rc=1; done; return $rc; }
# running_servers: the databases whose server runs here (cubrid server status, in English); a status that fails is not
# "nothing runs" (cub_master down is, and says so): then the reason and 1
running_servers() {
  local ss ssrc
  ss=$(timeout 30 "${EN[@]}" cubrid server status 2>&1 </dev/null); ssrc=$?
  if [ $ssrc -ne 0 ] && [[ $ss != *"is not running"* ]]; then
    echo "cubrid server status ended with $ssrc: $(printf '%s\n' "$ss" | grep -v '^@' | tail -1 | cut -c1-200)"; return 1
  fi
  printf '%s\n' "$ss" | awk '$1 == "Server" || $1 == "HA-Server" { print $2 }' | tr '\n' ' '
}
node_server_ensure() {   # node server_ensure <db>... : start only the ones that do not run (an undo may find them running)
  local db rc=0 up
  up=" $(running_servers) " || { echo "${up# }"; return 1; }
  for db in "$@"; do
    if [[ $up == *" $db "* ]]; then echo "already running: $db"; else node_detached cubrid server start "$db" || rc=1; fi
  done
  return $rc
}
node_server_stop() { local db rc=0 out; for db in "$@"; do out=$(cubrid server stop "$db" 2>&1 </dev/null) || rc=1; echo "$out"; [[ $out == *": fail"* ]] && rc=1; done; return $rc; }

node_master_down() {   # cub_master down (`cubrid master stop` is cub_commdb -A); the manager keeps running
  local i
  cub_master_running || { echo "no cub_master"; return 0; }
  cub_commdb -A </dev/null 2>&1
  for i in $(seq 1 30); do cub_master_running || { echo "cub_master stopped"; return 0; }; sleep 1; done
  echo "cub_master did not stop"
  return 1
}

node_ha_start() {   # heartbeat start for the whole node (every database of ha_db_list)
  local out rc
  out=$(node_detached cubrid heartbeat start)
  rc=$?
  echo "$out"
  [ $rc -eq 0 ] && [[ $out != *": fail"* ]]
}

node_ha_stop() {   # M16: the HA servers and log copies of this node must be gone after it, not only cub_master
  local out db left=""
  out=$(node_detached cubrid heartbeat stop)
  echo "$out"
  node_master_down || return 1
  for db in $(ha_dbs); do own_server_running "$db" && left+=" cub_server $db"; done
  own_proc_running copylogdb && left+=" copylogdb"
  own_proc_running applylogdb && left+=" applylogdb"
  [ -z "$left" ] || { echo "still running after the HA stop:$left"; return 1; }
}

node_master_start() { node_detached cub_master; sleep 2; cub_master_running; }

# ---- the full restart of an HA group (ha_task.sh): every node stops, then they start from the old master

# down [<db>...] : heartbeat stop (when HA runs), the given databases (running without HA) stop, the broker and the
# gateway stop (when they run), then cub_master (cub_commdb -A). Not cubrid service stop: the manager keeps running
# on every node (the screen keeps its answers during the restart; it is no part of HA).
# hb_on: 0 heartbeat runs, 1 it does not, 2 unknown (heartbeat status did not answer in 30 s: not "stopped")
hb_on() {
  local out rc
  cub_master_running || return 1
  out=$(timeout 30 "${EN[@]}" cubrid heartbeat status </dev/null 2>/dev/null); rc=$?
  [ $rc -eq 124 ] && return 2
  [[ $out == *"HA-Node Info"* ]]
}
node_down() {
  local on
  hb_on; on=$?
  [ $on = 2 ] && echo "heartbeat status did not answer in 30 s: heartbeat stop is tried anyway"
  # unknown: the stop is tried (it only fails when nothing runs); what is left is checked at the end
  [ $on != 1 ] && node_detached cubrid heartbeat stop
  [ $# -gt 0 ] && node_server_stop_ensure "$@"
  own_proc_running cub_broker && node_detached cubrid broker stop
  own_proc_running cub_gateway && node_detached cubrid gateway stop
  cub_master_running && node_master_down
  local p left=""
  for p in cub_master cub_broker cub_gateway cub_server copylogdb applylogdb; do own_proc_running "$p" && left+=" $p"; done
  [ -z "$left" ] && { echo "DOWN"; return 0; }
  echo "STILL_RUNNING$left"
  return 1
}

# ha_start_bg <tag> : cubrid heartbeat start in the background (the caller goes on at once: the old master alone
# stays to-be-active until a node it has no log copy of starts, although its heartbeat start itself ends after its
# process check, about 14 s on 11.4.5); ha_start_result <tag> reads its end: "RUNNING", or the output and "RC <status>".
# The same background run as bg_run (D21), under the tag hb.<tag>: bg_kill hb.<tag> ends it
node_ha_start_bg() { node_bg_run "hb.$1" ha_start; }
node_ha_start_result() { node_bg_result "hb.$1"; }

# ---- D21: starts the job waits for without a time limit. The job starts the command in the background through this
# script (bg_run), reads its end with short calls (bg_result) and, in between, how the databases it starts boot
# (boot_progress). A cancel ends the command with every process it started that is still its descendant (bg_kill);
# what left it (a daemon: cub_master, a server that detached) is listed and may go on booting.
bg_file() { printf '%s' "$CUBRID/tmp/ha_add_nodes_bg.$1"; }
# bg_run <tag> <action> [args...]: a start action of this script (ha_start, server_start, server_ensure, up_rest) in
# the background, run by this script itself (the same checks), its own session; "STARTED <pid>"
node_bg_run() {
  local tag=$1 f
  shift
  f=$(bg_file "$tag")
  mkdir -p "$CUBRID/tmp" || return 1
  rm -f "$f.out" "$f.rc" "$f.pid" "$f.call"
  # M08: its end is read from these files: they must be writable before anything starts
  { : > "$f.out" && : > "$f.rc" && rm -f "$f.rc"; } 2>/dev/null || { echo "cannot write $f.out and $f.rc"; rm -f "$f.out" "$f.rc"; return 1; }
  { printf '%s\n' "$(( $# + 2 ))"; printf '%s\0' --job "$JOB" "$@"; } > "$f.call" || { echo "cannot write $f.call"; rm -f "$f.out"; return 1; }
  ( close_fds; exec setsid bash -c 'bash "$1" --node < "$2.call" > "$2.out" 2>&1; echo $? > "$2.rc"' _ "$HERE_FILE" "$f" ) </dev/null >/dev/null 2>&1 &
  echo "$!" > "$f.pid"
  echo "STARTED $!"
}
# bg_result <tag>: "RUNNING", or the command's output and "RC <its status>" (its files go then); NOT_STARTED
node_bg_result() {
  local f rc out
  f=$(bg_file "$1")
  if [ ! -e "$f.rc" ]; then
    if [ -e "$f.out" ]; then echo "RUNNING"; return 0; fi
    echo "NOT_STARTED"; return 1
  fi
  rc=$(cat "$f.rc"); out=$(awk '/^@@BEGIN$/ { on=1; next } /^@@END / { on=0; next } on' "$f.out" 2>/dev/null)
  echo "$out"
  rc=$(sed -n 's/^@@END \([0-9]*\).*/\1/p' "$f.out" 2>/dev/null | tail -1)
  echo "RC ${rc:-1}"
  rm -f "$f.out" "$f.rc" "$f.pid" "$f.call"
  [ "${rc:-1}" = 0 ]
}
# descendants <pid>: the processes under it (children first)
descendants() {
  local c
  for c in $(awk -v p="$1" '{ s=$0; sub(/.*\) /, "", s); split(s, f, " "); if (f[2] == p) { n=split(FILENAME, q, "/"); print q[3] } }' /proc/[0-9]*/stat 2>/dev/null); do
    descendants "$c"; echo "$c"
  done
}
# bg_kill <tag> [<db>...]: TERM to the background command and every process under it, KILL after 10 s; "KILLED",
# then "LEFT <program> <pid> [<db>]" for this account's cub_master and the servers of <db> that run (started by it
# and detached, or running before): the next stop stops them
node_bg_kill() {
  local tag=$1 f p ps i db
  shift
  f=$(bg_file "$tag")
  p=$(cat "$f.pid" 2>/dev/null)
  if [[ $p =~ ^[0-9]+$ ]] && [ -d "/proc/$p" ]; then
    ps="$(descendants "$p") $p"
    kill -TERM $ps 2>/dev/null
    for i in 1 2 3 4 5 6 7 8 9 10; do
      local alive=""
      for p in $ps; do [ -d "/proc/$p" ] && alive+=" $p"; done
      [ -z "$alive" ] && break
      sleep 1
    done
    for p in $ps; do kill -KILL "$p" 2>/dev/null; done
  fi
  rm -f "$f.out" "$f.rc" "$f.pid" "$f.call"
  echo KILLED
  for p in $(own_pids cub_master); do echo "LEFT cub_master $p"; done
  for db in "$@"; do for p in $(own_server_pids "$db"); do echo "LEFT cub_server $p $db"; done; done
  return 0
}
own_pids() {   # own_pids <program>: this account's processes running it (argv0 or after an emulator)
  local f c
  for f in /proc/[0-9]*; do
    [ -O "$f" ] || continue
    c=$(tr '\0' ' ' < "$f/cmdline" 2>/dev/null) || continue
    case " $c" in " $1 "*|*"/$1 "*) echo "${f#/proc/}" ;; esac
  done
}
own_server_pids() {   # own_server_pids <db>
  local f c
  for f in /proc/[0-9]*; do
    [ -O "$f" ] || continue
    c=$(tr '\0' ' ' < "$f/cmdline" 2>/dev/null) || continue
    case " $c" in *"cub_server $1 "*|*"cub_server $1") echo "${f#/proc/}" ;; esac
  done
}
# boot_progress <db>...: "BOOT <db> <state> [<percent> <phase>]" per database. state: none (no server process),
# starting (a process; no recovery seen in its error log yet), recovering, recovered (recovery finished, not yet
# registered), registered (cub_master lists it: it takes connections). Recovery start and end (-1128, -1129) are
# always in the server error log; the percent (-1301, REDO or UNDO) only when recovery_progress_logging_interval > 0
node_boot_progress() {
  local db pid st reg log pct ph line
  reg=$(timeout 30 "${EN[@]}" cubrid server status 2>/dev/null </dev/null)
  for db in "$@"; do
    pid=$(own_server_pids "$db" | head -1)
    if [ -z "$pid" ]; then echo "BOOT $db none"; continue; fi
    if printf '%s\n' "$reg" | grep -qE "^ *(HA-)?Server $db \("; then echo "BOOT $db registered"; continue; fi
    st=starting pct="" ph=""
    # the server's error log of this start: the newest one of the database (each start opens a new one; no find on
    # some installs, so a glob)
    log=""
    for line in "$CUBRID/log/server/${db}_"*.err; do [ -f "$line" ] && { [ -z "$log" ] || [ "$line" -nt "$log" ]; } && log=$line; done
    if [ -n "$log" ]; then
      grep -q 'CODE = -1128 ' "$log" 2>/dev/null && st=recovering
      grep -q 'CODE = -1129 ' "$log" 2>/dev/null && st=recovered
      if [ "$st" = recovering ]; then
        line=$(grep -oE 'Log recovery: (REDO|UNDO) [^(]*\([0-9]+/[0-9]+\), [0-9]+' "$log" 2>/dev/null | tail -1)
        if [ -n "$line" ]; then ph=$(printf '%s' "$line" | sed -E 's/^Log recovery: (REDO|UNDO).*/\1/'); pct=${line##*, }; fi
      fi
    fi
    echo "BOOT $db $st${pct:+ $pct $ph}"
  done
  return 0
}

# manager_start: cubrid manager start from the account's home folder. The manager keeps the folder it starts in,
# and the caller's may be / or a job folder (the job runs in the folder of the manager that started it); started
# in /, dbmtuserlogin fails (a csql notice goes to stderr and the manager takes it as an error)
node_manager_start() (
  local d=${HOME:-}
  [ -n "$d" ] && [ -d "$d" ] || d=$(getent passwd "$(id -un)" | cut -d: -f6)
  [ -n "$d" ] && cd "$d" || { echo "cannot go to the home folder of $(id -un) (${d:-none})"; exit 1; }
  node_detached cubrid manager start
)

# up_rest <broker 0|1> <manager 0|1> <gateway 0|1> [<db>...] : after the HA start, what ran before the stop besides
# HA. The manager is not stopped by down; it is started (from the home folder) only when it ran and is gone.
node_up_rest() {
  local b=$1 m=$2 g=$3 rc=0
  shift 3
  if [ $# -gt 0 ]; then node_server_ensure "$@" || rc=1; fi
  if [ "$b" = 1 ] && ! own_proc_running cub_broker; then node_detached cubrid broker start || rc=1; fi
  if [ "$g" = 1 ] && ! own_proc_running cub_gateway; then node_detached cubrid gateway start || rc=1; fi
  if [ "$m" = 1 ] && ! own_proc_running cub_manager; then node_manager_start || rc=1; fi
  return $rc
}

# repl_info <db> <master> <copy folder> : where this node's copy and apply of the master's log stand (cubrid applyinfo
# -L -r -a -v, as DBA without a password: util_cs.c). One line each: MASTER_EOF, MASTER_STATE (the master's log header,
# read from the master), COPIED_EOF, COPIED_APPEND (the copied log here), APPLIED_FINAL (the applier's saved final LSA,
# db_ha_apply_info), COPY_DELAY, APPLY_DELAY (pages: master EOF - copied append, copied EOF - applied final). A part
# applyinfo could not read is missing (it exits 0 anyway); a broken copied log can keep it from ending: 40 s limit.
node_repl_info() {
  local out
  out=$(timeout 40 "${EN[@]}" cubrid applyinfo -L "$3" -r "$2" -a -v "$1" 2>&1 </dev/null)
  printf '%s\n' "$out" | awk -F' *: *' '
    /\*\*\* Applied Info/ { sec="applied"; next }
    /\*\*\* Copied Active Info/ { sec="copied"; next }
    /\*\*\* +Active Info/ { sec="master"; next }
    /\*\*\* Delay in Copying/ { sec="copydelay"; next }
    /\*\*\* Delay in Applying/ { sec="applydelay"; next }
    { k=$1; sub(/^ +/, "", k); v=$2; gsub(/ /, "", v) }
    sec == "applied" && k == "Final LSA" { print "APPLIED_FINAL=" v }
    sec == "applied" && k == "Required LSA" { print "APPLIED_REQUIRED=" v }
    sec == "copied" && k == "EOF LSA" { print "COPIED_EOF=" v }
    sec == "copied" && k == "Append LSA" { print "COPIED_APPEND=" v }
    sec == "master" && k == "EOF LSA" { print "MASTER_EOF=" v }
    sec == "master" && k == "HA server state" { print "MASTER_STATE=" v }
    sec == "copydelay" && k == "Delayed log page count" { print "COPY_DELAY=" v }
    sec == "applydelay" && k == "Delayed log page count" { print "APPLY_DELAY=" v }'
  # the first error line, when a part failed
  # an error line, not a value line such as "Fail count                     : 0" ("<label> : <value>")
  printf '%s\n' "$out" | awk 'index($0, " : ") == 0 && tolower($0) ~ /error|fail|cannot|unable/ { print "NOTE=" substr($0, 1, 300); exit }'
  return 0
}

# repl_scan <db> <copy folder> <first page> <last page> : the log records of those pages of the copied log
# (cubrid applyinfo -L -p: one "offset:NNNN (tid:.. ... type:T)" line per record that starts on the page,
# log_applier.c), as "REC <page> <offset> <type>"; "SCAN_FAILED <page>" when a page could not be read
node_repl_scan() {
  local db=$1 dir=$2 p out
  for (( p = $3; p <= $4; p++ )); do
    out=$(timeout 30 "${EN[@]}" cubrid applyinfo -L "$dir" -p "$p" "$db" 2>&1 </dev/null)
    if ! printf '%s\n' "$out" | grep -q "^Log page $p "; then echo "SCAN_FAILED $p"; continue; fi
    printf '%s\n' "$out" | sed -n "s/^offset:0*\([0-9][0-9]*\) (.* type:\([0-9]*\)).*/REC $p \1 \2/p"
  done
  return 0
}

# undo forms: done when there is nothing left to do (the state may already be the wanted one, e.g. heartbeat stopped)
node_server_stop_ensure() {   # stop only the ones that run
  local db rc=0 up
  up=" $(running_servers) " || { echo "${up# }"; return 1; }
  for db in "$@"; do
    if [[ $up == *" $db "* ]]; then node_server_stop "$db" || rc=1; else echo "not running: $db"; fi
  done
  return $rc
}
node_reload_ensure() {   # reload when heartbeat runs; without heartbeat the files are read at the next start
  local out rc
  cub_master_running || { echo "cub_master is not running: nothing to reload"; return 0; }
  out=$(timeout 30 "${EN[@]}" cubrid heartbeat status </dev/null 2>&1)
  rc=$?
  # no answer is not "no heartbeat": the reload is not skipped then
  [ $rc -eq 124 ] && { echo "heartbeat status did not answer in 30 s"; return 1; }
  case $out in *"not configured for HA"*) echo "not in HA mode: nothing to reload"; return 0 ;; esac
  node_reload
}
repl_procs() {   # repl_procs <node>: copylogdb/applylogdb processes of this account for that node (M18)
  local f a
  for f in /proc/[0-9]*/cmdline; do
    [ -O "${f%/cmdline}" ] || continue
    a=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
    case $a in *copylogdb*"@$1 "*|*copylogdb*"@$1"|*applylogdb*"_$1 "*|*applylogdb*"_$1") echo "$a" ;; esac
  done
}
node_repl_stop_ensure() {   # repl stop <node>; done when no log copy or apply process for that node is left
  local out
  local i
  out=$(node_detached cubrid heartbeat repl stop "$1")
  echo "$out"
  for i in 1 2 3 4 5 6 7 8 9 10; do
    out=$(repl_procs "$1")
    [ -z "$out" ] && return 0
    sleep 1
  done
  echo "still running: $out"
  return 1
}

# node busy <action> [args...] : the processes of that node action that still run ("BUSY <command line>"), rc 1 if any.
# Used before undoing on a node whose connection broke while the action ran.
node_busy() {
  local action=$1 f a pat=() p hit=0
  shift
  case $action in
    restore) pat=("restoreslave" " $1 ") ;;
    first_copylog) pat=("copylogdb" "$1@$2") ;;
    cubrid|backup) pat=("backupdb" "") ;;
    ha_start|ha_stop|reload|reload_ensure|repl|repl_stop_ensure) pat=("cubrid heartbeat " "") ;;
    server_start|server_ensure|server_stop|server_stop_ensure) pat=("cubrid server " "") ;;
    master_down|master_start) pat=("cub_commdb" "") ;;
    down|ha_start_bg|up_rest) pat=("cubrid " "") ;;
    *) return 0 ;;
  esac
  for f in /proc/[0-9]*/cmdline; do
    # not this call itself (its shell, the ssh session's shell, the pipeline of this loop)
    case ${f%/cmdline} in "/proc/$$"|"/proc/$PPID"|"/proc/$BASHPID") continue ;; esac
    # M18: this account's processes only (another account's CUBRID is not this job's command)
    [ -O "${f%/cmdline}" ] || continue
    a=$( { tr '\0' ' ' < "$f"; } 2>/dev/null ) || continue
    [[ $a == *"${pat[0]}"* ]] || continue
    # the utilities that change something, not someone's status call
    case ${pat[0]} in
      "cubrid heartbeat "|"cubrid server ") [[ $a =~ cubrid\ (heartbeat|server)\ (start|stop|reload|repl|replication) ]] || continue ;;
      "cubrid ") [[ $a =~ cubrid\ (heartbeat|server|service|broker|manager|gateway)\ (start|stop) || $a == *cub_commdb* ]] || continue ;;
    esac
    [ -z "${pat[1]}" ] || [[ $a == *"${pat[1]}"* ]] || continue
    echo "BUSY $a"; hit=1
  done
  [ $hit = 0 ]
}

node_reload() {
  local out rc
  out=$(cubrid heartbeat reload 2>&1 </dev/null)
  rc=$?
  echo "$out"
  [ $rc -eq 0 ] && [[ $out != *fail* ]]
}

node_repl() {   # node repl <start|stop> <node> : success only when the output has no failure line
  local out rc
  # the text checked below ("not listed") is the English message: the utility runs in English (EN)
  out=$(node_detached "${EN[@]}" cubrid heartbeat repl "$1" "$2")
  rc=$?
  echo "$out"
  [ $rc -eq 0 ] && [[ $out != *": fail"* ]] && [[ $out != *"not listed"* ]]
}

node_server_pids() {   # node server_pids <db>... : "<db> <pid> <pid start time>" (none when it does not run)
  local st db pid
  st=$("${EN[@]}" cubrid server status 2>/dev/null </dev/null)
  for db in "$@"; do
    pid=$(printf '%s\n' "$st" | sed -n "s/^ *\(HA-\)\{0,1\}Server $db (.*pid \([0-9]*\)).*/\2/p" | head -1)
    echo "$db ${pid:-none} $(proc_start "${pid:-0}")"
  done
}

# hb_status: heartbeat status as it prints it, then a mark the caller decides by (not the message text, which the
# engine translates): HB_NO_MASTER when no cub_master of this account runs (HA surely does not run; the status then
# says "++ cubrid master is not running." with exit 1), HB_STATUS_TIMEOUT when it did not answer in 30 s (unknown)
node_hb_status() {
  local out rc
  out=$(timeout 30 "${EN[@]}" cubrid heartbeat status 2>&1 </dev/null); rc=$?
  printf '%s\n' "$out"
  [ $rc -eq 124 ] && { echo "HB_STATUS_TIMEOUT"; return $rc; }
  if ! cub_master_running || [[ $out == *"master is not running"* ]]; then echo "HB_NO_MASTER"; fi
  return $rc
}

node_exists() {   # a missing log copy folder of a node in the HA lists now is one HA will make: journaled (M04)
  local p
  for p in "$@"; do
    if [ -e "$p" ]; then echo "EXISTS $p"; else echo "MISSING $p"; is_copy_dir "$p" && journal_add "$p"; fi
  done
  return 0
}
# old_copies check|remove <path>... : the log copy folders an earlier node of a name being added left on this node
# (<copy base>/<db>_<node>, see is_old_copy_path). check: "OLD <path> <folder 0|1> <copy log <db>_lgat 0|1> <processes>"
# and "PROC <path> <pid> <command line>" for each copylogdb or applylogdb that runs on it (-L names the folder or its
# real path). remove: nothing is removed while such a process runs (rc 1); else "REMOVED <path> <files in it>" or
# "NONE <path>". The manual's order: replication stopped (no process), then the folder, then the applied position
old_copy_procs() {   # old_copy_procs <path>: "<pid> <command line>" of the processes that copy into or apply from it
  local f c r a=() i
  r=$(readlink -m "$1")
  for f in /proc/[0-9]*; do
    [ -O "$f" ] || continue
    c=$(tr '\0' ' ' < "$f/cmdline" 2>/dev/null) || continue
    case " $c" in *" copylogdb "*|*" applylogdb "*) ;; *) continue ;; esac
    read -ra a <<< "$c"
    for (( i = 0; i + 1 < ${#a[@]}; i++ )); do
      if [ "${a[$i]}" = -L ] && { [ "${a[$((i + 1))]}" = "$1" ] || [ "$(readlink -m "${a[$((i + 1))]}")" = "$r" ]; }; then
        echo "${f#/proc/} $c"; break
      fi
    done
  done
}
node_old_copies() {
  local op=$1 p pr n lg rc=0
  shift
  for p in "$@"; do
    pr=$(old_copy_procs "$p")
    n=0; [ -n "$pr" ] && n=$(printf '%s\n' "$pr" | wc -l)
    if [ "$op" = check ]; then
      lg=0; [ -f "$p/$(basename "$p" | sed 's/_[^_]*$//')_lgat" ] && lg=1
      echo "OLD $p $([ -d "$p" ] && echo 1 || echo 0) $lg $n"
      [ -n "$pr" ] && printf '%s\n' "$pr" | sed "s|^|PROC $p |"
      continue
    fi
    if [ "$n" -gt 0 ]; then echo "RUNNING $p $(one_line "$pr" | cut -c1-300)"; rc=1; continue; fi
    if [ -e "$p" ] || [ -L "$p" ]; then
      echo "REMOVED $p $(ls -A "$p" 2>/dev/null | tr '\n' ' ' | cut -c1-500)"
      rm -rf -- "$p" || { echo "FAILED $p"; rc=1; }
    else
      echo "NONE $p"
    fi
  done
  return $rc
}
# realpath <path>... : "REAL <path> <real path>" (links resolved; the part that does not exist yet stays as written)
node_realpath() { local p; for p in "$@"; do echo "REAL $p $(readlink -m "$p")"; done; }

# keep_old <db> [<node>...] : move what is there aside; print MOVED/PARENT/CREATED/EMPTY lines. The volume and log
# folders come from this node's databases.txt, the log copy folders are <copy base>/<db>_<node> of the given HA nodes
# only (not every <db>_* name: another database can be called <db>_something)
# (PARENT: a missing parent folder that mkdir -p creates, outermost first)
node_keep_old() {
  local suffix=".ha_add_nodes_$JOB" db=$1 vol log home p d a x paths=() parents
  shift
  vol=$(db_field "$db" 2); log=$(db_field "$db" 4); home=$(copy_base)
  [ -n "$vol" ] && [ -n "$log" ] || { echo "no databases.txt line for $db"; return 1; }
  paths=("$vol")
  [ "$log" = "$vol" ] || paths+=("$log")
  for p in "${paths[@]}"; do
    if [ -d "$p" ] && [ -n "$(ls -A "$p" 2>/dev/null)" ]; then
      mv "$p" "$p$suffix" && echo "MOVED $p" && journal_add "$p" || return 1
    fi
  done
  for x in "$@"; do
    d="$home/${db}_$x"
    [ -d "$d" ] || continue
    mv "$d" "$d$suffix" && echo "MOVED $d" && journal_add "$d" || return 1
  done
  for p in "${paths[@]}"; do
    if [ -d "$p" ]; then echo "EMPTY $p"; journal_add "$p"; continue; fi
    parents=() a=$(dirname "$p")
    while [ ! -e "$a" ] && [ "$a" != / ]; do parents=("$a" "${parents[@]}"); a=$(dirname "$a"); done
    mkdir -p "$p" || return 1
    for a in "${parents[@]}"; do echo "PARENT $a"; done
    echo "CREATED $p"
    journal_add "$p" "${parents[@]}"
  done
}

node_mkdir() {   # mkdir <path>... : the folders made here are journaled (their rmdir_empty does not depend on the conf)
  local p
  for p in "$@"; do [ -d "$p" ] || { mkdir -p "$p" && journal_add "$p"; } || return 1; done
}

node_move_back() {   # node move_back <path> <moved path>
  [ -e "$2" ] || { echo "nothing at $2"; return 0; }
  if [ -e "$1" ]; then rm -rf "$1" || return 1; fi
  mv "$2" "$1" && echo "moved back $1"
}

# node clear <created|empty> <path> : what the job wrote into a folder it created (or found empty)
node_clear() {
  case $1 in
    created) rm -rf "$2" ;;
    empty) [ -d "$2" ] || return 0; ( shopt -s dotglob nullglob; rm -rf -- "$2"/* ) ;;
  esac
}

node_remove() { local p; for p in "$@"; do rm -rf "$p"; done; }

# apply_rows <db> <copy folder>...: is there an applied position (db_ha_apply_info) for that log copy path in this
# node's database? applyinfo -a reads it as DBA without a password (AU_DISABLE_PASSWORDS), with or without the
# folder: "ROW <path> <path of the row>", "NOROW <path>" ("Can't generate the applied info ..."), or "UNKNOWN <path> <first line>".
# "NOHA <path>": ha_mode is not on for <db> here (a single server becoming the master): no applylogdb keeps a position
# then, and applyinfo -a refuses such a server ("not configured for HA"), so it is not asked. Judged by this node's
# settings as applyinfo itself reads them for that refusal (ha_mode_of), not by the message (written in the server's language)
node_apply_rows() {
  local db=$1 p q out c st cs hm
  shift
  hm=$(ha_mode_of "$db")
  case ${hm,,} in
    ""|off|no) for p in "$@"; do echo "NOHA $p"; done; return 0 ;;
  esac
  for p in "$@"; do
    # the row keeps the real path of the copy folder (applylogdb). applyinfo resolves the given path only when the
    # folder still exists (log_applier.c), so a removed folder under a symbolic link is asked for by both forms
    q=$(readlink -m "$p"); st="" cs=("$q")
    [ "$q" = "$p" ] || cs+=("$p")
    for c in "${cs[@]}"; do
      out=$(timeout 40 "${EN[@]}" cubrid applyinfo -L "$c" -a "$db" 2>&1 </dev/null)
      if printf '%s\n' "$out" | sed -n '/\*\*\* Applied Info/,/\*\*\* Copied/p' | grep -q '^Insert count'; then st="ROW $p $c"; break
      elif [[ $out == *"Can't generate the applied info"* ]]; then st=${st:-"NOROW $p"}
      else st="UNKNOWN $p $(printf '%s\n' "$out" | grep -v '^[[:space:]]*$' | head -1 | cut -c1-200)"; break
      fi
    done
    echo "$st"
  done
  return 0
}

node_restore() {   # restore <db> <backup dir> <master> <source state>
  # -u: the volumes go where this node's databases.txt says, not where they were on the master
  local log
  log=$(db_field "$1" 4)
  cp -f "$2/${1}_bkvinf" "$log/" || return 1
  cubrid restoreslave -s "$4" -m "$3" -u -B "$2" "$1" 2>&1 </dev/null
}

node_first_copylog() {   # first_copylog <db> <master> : into <copy base>/<db>_<master>
  local dir
  dir="$(copy_base)/${1}_$2"
  # journaled when made here: its undo (remove) stays allowed after cubrid_ha.conf is put back (a second rollback)
  [ -d "$dir" ] || { mkdir -p "$dir" && journal_add "$dir"; } || return 1
  echo "DIR $dir"
  "${EN[@]}" cub_admin copylogdb -L "$dir" -m async --start-page-id=-1 "$1@$2" 2>&1 </dev/null
}

node_backup() {   # backup <db> <dir> : online full backup (on the backup source)
  mkdir -p "$2" && chmod 700 "$2" || return 1
  cubrid backupdb -C -D "$2" -o "$2/backup.out" --no-check "$1@localhost" 2>&1 </dev/null
}

# recv <file> <size> <sha256> [--append] : the rest of stdin into <file>.part; when the size and sha256 match, the
# part file becomes <file>. recv_size <file> : bytes already in <file>.part (to continue after a broken transfer)
node_recv() {
  local f=$1 size=$2 sum=$3 got
  # the master's database backup: readable by this account only (folders 0700, files 0600)
  umask 077
  mkdir -p "${f%/*}" || return 1
  # folders made earlier (the transfer test, an earlier part) may have the account's default mode
  chmod 700 "${f%/*}" "${f%/*/*}" 2>/dev/null
  if [ "${4:-}" = --append ]; then cat >> "$f.part" || return 1; else cat > "$f.part" || return 1; fi
  got=$(wc -c < "$f.part" | tr -d ' ')
  [ "$got" = "$size" ] || { echo "SIZE $got"; return 1; }
  [ "$(sha256sum "$f.part" | cut -d' ' -f1)" = "$sum" ] || { echo "sha256 differs"; rm -f "$f.part"; return 1; }
  mv -f "$f.part" "$f" && echo "OK $f"
}
node_recv_size() { local n; n=$(wc -c < "$1.part" 2>/dev/null | tr -d ' '); echo "SIZE ${n:-0}"; }

node_version() {
  echo "SCRIPT_VERSION=$SCRIPT_VERSION"
  echo "CUBRID_VERSION=$("$CUBRID/bin/cubrid_rel" 2>/dev/null </dev/null | grep -m1 CUBRID | sed -n 's/.*(\([0-9][0-9.]*\)[-)].*/\1/p')"
  echo "CUBRID=$CUBRID"
  echo "SELF_SHA256=$(sha256sum "$HERE_FILE" | cut -d' ' -f1)"
  echo "ME=$(id -un)"
  echo "ME_UID=$(id -u)"
  # the owner's primary group and whether anyone else is in it (group write is allowed only for a group of one)
  local o on g p
  o=$(stat -c %u "$HERE_FILE"); on=$(getent passwd "$o" | cut -d: -f1); g=$(getent passwd "$o" | cut -d: -f4)
  echo "OWNER_GID=$g"
  echo "GROUP_OTHERS=$( { getent group "$g" | cut -d: -f4 | tr ',' '\n' | grep -vx "$on"; getent passwd | awk -F: -v g="$g" -v o="$o" '$4 == g && $3 != o { print $1 }'; } | sed '/^$/d' | sort -u | tr '\n' ' ')"
  # the file and every folder up to / (real paths: HERE_FILE is resolved)
  p=$HERE_FILE
  while :; do
    echo "PERM $(stat -c '%u %g %a' "$p" 2>/dev/null) $p"
    [ "$p" = / ] && break
    p=$(dirname "$p")
  done
}


# --------------------------------------------------------------------------- what a call may touch

# Every call names its job (--job <uuid>); the paths a call may change are this job's marked paths, the setting files,
# and the paths of the HA databases that this node computes itself from its databases.txt and cubrid_ha.conf.
CONF_FILES=()
set_conf_files() { CONF_FILES=("$CUBRID/conf/cubrid.conf" "$CUBRID/conf/cubrid_ha.conf" "$CUBRID_DATABASES/databases.txt" "$CUBRID/conf/cubrid_hosts.conf"); }
is_conf() { local f; for f in "${CONF_FILES[@]}"; do [ "$1" = "$f" ] && return 0; done; return 1; }
tag_ok() { [[ $1 =~ ^${JOB}\.[0-9]+$ ]]; }
db_field() { awk -v db="$1" -v n="$2" '{ t=$0; sub(/^[ \t]+/, "", t); split(t, g, /[ \t]+/) } t !~ /^#/ && g[1] == db { print g[n]; exit }' "$CUBRID_DATABASES/databases.txt" 2>/dev/null; }
copy_base() {
  local b
  b=$(conf_get "$CUBRID/conf/cubrid_ha.conf" "[common]" ha_copy_log_base)
  printf '%s' "${b:-$CUBRID_DATABASES}"
}
ha_dbs() { local v; v=$(conf_get "$CUBRID/conf/cubrid_ha.conf" "[common]" ha_db_list); v=${v//[[:blank:]]/}; printf '%s\n' "${v//,/ }"; }
is_ha_db() { [[ " $(ha_dbs) " == *" $1 "* ]] && [ -n "$(db_field "$1" 2)" ]; }
d_paths() { local db; for db in $(ha_dbs); do db_field "$db" 2; db_field "$db" 4; done; }
is_d_path() { local p; for p in $(d_paths); do [ "$1" = "$p" ] && return 0; done; return 1; }
# M04: the folders this node made, moved or saw missing for this job (restore, keep_old, the log copy folders HA is about
# to make). Their undo stays allowed after the setting files were put back (a second rollback): the checks above read
# the files as they are now
journal_file() { printf '%s/tmp/ha_add_nodes_paths.%s' "$CUBRID" "$JOB"; }
journal_add() { local p; for p in "$@"; do valid_path "$p" && ! in_journal "$p" && printf '%s\n' "$p" >> "$(journal_file)"; done; return 0; }
in_journal() { [ -f "$(journal_file)" ] && grep -qxF "$1" "$(journal_file)"; }
holds_d_path() { local p; for p in $(d_paths); do [[ $p == "$1"/* ]] && return 0; done; return 1; }
under_backup() { [[ $1 == */ha_add_nodes_backup/$JOB || $1 == */ha_add_nodes_backup/$JOB/* || $1 == */ha_add_nodes_backup/$JOB.preflight || $1 == */ha_add_nodes_backup/$JOB.preflight/* ]]; }
is_marked() { [[ $1 == *".ha_add_nodes_$JOB" ]]; }
is_copy_dir() {   # <copy base>/<HA database>_<node of ha_node_list or ha_replica_list>
  local b n db x
  b=$(copy_base); [[ $1 == "$b"/* ]] || return 1
  n=${1#"$b"/}; [[ $n == */* ]] && return 1
  for db in $(ha_dbs); do
    for x in $(for k in ha_node_list ha_replica_list; do v=$(conf_get "$CUBRID/conf/cubrid_ha.conf" "[common]" $k); v=${v#*@}; v=${v//[[:blank:]]/}; printf '%s\n' "${v//:/ }"; done); do
      [ "$n" = "${db}_$x" ] && return 0
    done
  done
  return 1
}
# <copy base>/<db>_<node>: directly under this node's copy base, <db> a database of this node's databases.txt and <node>
# a host name. An earlier node of that name may no longer be in the HA lists, so is_copy_dir does not cover it
is_old_copy_path() {
  local b n db
  b=$(copy_base); [[ $1 == "$b"/* ]] || return 1
  n=${1#"$b"/}; [[ $n == */* || $n != *_* ]] && return 1
  db=${n%_*}
  valid_name "${n##*_}" && valid_name "$db" && [ -n "$(db_field "$db" 2)" ]
}
paths_ok() { local p; for p in "$@"; do valid_path "$p" || return 1; done; }
names_ok() { local n; for n in "$@"; do valid_name "$n" || return 1; done; }
entries_ok() {   # <section> <key> <value> ...
  while [ $# -ge 3 ]; do
    [[ $1 == "[common]" || ( $1 =~ ^\[@[A-Za-z0-9][A-Za-z0-9._-]*\]$ ) || ( $1 == "[service]" && $2 == service ) ]] || return 1
    [[ $2 =~ ^[a-z_]+$ ]] || return 1
    [[ $3 =~ ^[A-Za-z0-9@:,._/-]*$ ]] || return 1
    shift 3
  done
  [ $# -eq 0 ]
}
# allowed <action> <args...> : 0 when this call may run
allowed() {
  local a=$1 p
  shift
  case $a in
    version|info|hb_status) return 0 ;;
    resolve|mode|server_pids|server_start|server_ensure|server_stop|server_stop_ensure) names_ok "$@" ;;
    free|writable|exists|realpath) paths_ok "$@" ;;
    master_down|master_start|ha_start|ha_stop|reload|reload_ensure) [ $# -eq 0 ] ;;
    down) names_ok "$@" ;;
    ha_start_bg|ha_start_result|bg_result) [ $# -eq 1 ] && tag_ok "$1" ;;
    # D21: a start action in the background (its own arguments are checked as for the action itself)
    bg_run) tag_ok "$1" && case ${2:-} in ha_start|server_start|server_ensure|up_rest) allowed "${@:2}" ;; *) false ;; esac ;;
    bg_kill) [[ ${1:-} =~ ^(hb\.)?${JOB}\.[0-9]+$ ]] && { shift; names_ok "$@"; } ;;
    boot_progress) [ $# -ge 1 ] && names_ok "$@" ;;
    up_rest) [[ ${1:-} =~ ^[01]$ && ${2:-} =~ ^[01]$ && ${3:-} =~ ^[01]$ ]] && { shift 3; names_ok "$@"; } ;;
    repl) [[ $1 == start || $1 == stop ]] && names_ok "$2" && [ $# -eq 2 ] ;;
    repl_stop_ensure) [ $# -eq 1 ] && names_ok "$1" ;;
    repl_info) [ $# -eq 3 ] && names_ok "$1" "$2" && paths_ok "$3" ;;
    repl_scan) [ $# -eq 4 ] && names_ok "$1" && paths_ok "$2" && [[ $3 =~ ^[0-9]{1,15}$ && $4 =~ ^[0-9]{1,15}$ ]] ;;
    busy) [[ $1 =~ ^[a-z_]+$ ]] ;;
    conf_edit) [[ $1 == "$CUBRID/conf/cubrid.conf" || $1 == "$CUBRID/conf/cubrid_ha.conf" ]] && tag_ok "$2" && { shift 2; entries_ok "$@"; } ;;
    dbtxt_put) tag_ok "$1" && names_ok "$2" && paths_ok "$3" "$5" && [[ $4 =~ ^[A-Za-z0-9._:-]+$ ]] && { [ -z "${6:-}" ] || { [[ $6 == file:* ]] && valid_path "${6#file:}"; }; } ;;
    dbtxt_add_hosts) tag_ok "$1" && [[ $2 =~ ^[A-Za-z0-9._,-]+$ ]] && { shift 2; names_ok "$@"; } ;;
    undo_file) is_conf "$1" && tag_ok "$2" && { [ $# -eq 2 ] || { [ $# -eq 3 ] && tag_ok "$3"; }; } ;;
    port_listen) [ $# -eq 4 ] && tag_ok "$1" && [[ $2 == - || $2 =~ ^[0-9]{1,5}$ ]] && [[ $3 =~ ^[0-9]{1,5}$ && $4 =~ ^[0-9]{1,3}$ ]] ;;
    port_listen_end) [ $# -eq 1 ] && tag_ok "$1" ;;
    port_probe) [ $# -eq 4 ] && valid_name "$1" && [[ $2 == - || $2 =~ ^[0-9]{1,5}$ ]] && [[ $3 == - || $3 =~ ^[0-9]{1,5}$ ]] && [[ $4 =~ ^[A-Za-z0-9._-]{1,128}$ ]] ;;
    sa_utils) names_ok "$@" ;;
    sha_files) [ $# -ge 1 ] && { for p in "$@"; do is_conf "$p" || return 1; done; } ;;
    undo_sha) [ $# -ge 2 ] && [ $(( $# % 2 )) -eq 0 ] && while [ $# -ge 2 ]; do is_conf "$1" && tag_ok "$2" || return 1; shift 2; done ;;
    mkdir) for p in "$@"; do valid_path "$p" && { under_backup "$p" || [ "$p" = "$(copy_base)" ]; } || return 1; done ;;
    recv|recv_size) valid_path "$1" && under_backup "$1" ;;
    remove) for p in "$@"; do valid_path "$p" && { under_backup "$p" || is_marked "$p" || is_copy_dir "$p" || in_journal "$p"; } || return 1; done ;;
    apply_rows) [ $# -ge 2 ] && valid_name "$1" || return 1; shift; for p in "$@"; do valid_path "$p" || return 1; done ;;
    old_copies) [[ $1 == check || $1 == remove ]] && [ $# -ge 2 ] || return 1; shift; for p in "$@"; do valid_path "$p" && is_old_copy_path "$p" || return 1; done ;;
    clear) [[ $1 == created || $1 == empty ]] && valid_path "$2" && { is_d_path "$2" || in_journal "$2"; } ;;
    move_back) valid_path "$1" && [ "$2" = "$1.ha_add_nodes_$JOB" ] && { [ ! -e "$2" ] || is_d_path "$1" || is_copy_dir "$1" || in_journal "$1"; } ;;
    rmdir_empty) valid_path "$1" && { under_backup "$1" || [[ $1 == */ha_add_nodes_backup ]] || [ "$1" = "$(copy_base)" ] || is_d_path "$1" || holds_d_path "$1" || in_journal "$1"; } ;;
    keep_old) is_ha_db "$1" && { shift; names_ok "$@"; } ;;
    restore) is_ha_db "$1" && valid_path "$2" && under_backup "$2" && names_ok "$3" && [[ $4 == master || $4 == slave || $4 == replica ]] ;;
    first_copylog) is_ha_db "$1" && names_ok "$2" ;;
    archive_info|used_bytes|getent_ips) names_ok "$@" ;;
    hosts_write) tag_ok "$1" && { [ "$2" = - ] || valid_name "$2"; } && { shift 2; for p in "$@"; do valid_name "${p%%=*}" && [[ ${p#*=} =~ ^([0-9]{1,3}\.){3}[0-9]{1,3}$ ]] || return 1; done; } ;;
    backup) names_ok "$1" && [ -n "$(db_field "$1" 2)" ] && valid_path "$2" && under_backup "$2" ;;
    *) return 1 ;;
  esac
}

node_dispatch() {
  local action=$1
  shift
  case $action in
    info) node_info ;;
    resolve) node_resolve "$@" ;;
    free) node_free_bytes "$@" ;;
    writable) node_writable "$@" ;;
    realpath) node_realpath "$@" ;;
    mode) node_mode "$@" ;;
    repl_info) node_repl_info "$@" ;;
    repl_scan) node_repl_scan "$@" ;;
    conf_edit) node_conf_edit "$@" ;;
    dbtxt_put) node_dbtxt_put "$@" ;;
    dbtxt_add_hosts) node_dbtxt_add_hosts "$@" ;;
    undo_file) node_undo_file "$@" ;;
    sha_files) node_sha_files "$@" ;;
    sa_utils) node_sa_utils "$@" ;;
    port_listen) node_port_listen "$@" ;;
    port_listen_end) node_port_listen_end "$@" ;;
    port_probe) node_port_probe "$@" ;;
    undo_sha) node_undo_sha "$@" ;;
    server_start) node_server_start "$@" ;;
    server_ensure) node_server_ensure "$@" ;;
    server_stop) node_server_stop "$@" ;;
    master_down) node_master_down ;;
    master_start) node_master_start ;;
    ha_start) node_ha_start ;;
    ha_stop) node_ha_stop ;;
    down) node_down "$@" ;;
    ha_start_bg) node_ha_start_bg "$@" ;;
    ha_start_result) node_ha_start_result "$@" ;;
    bg_run) node_bg_run "$@" ;;
    bg_result) node_bg_result "$@" ;;
    bg_kill) node_bg_kill "$@" ;;
    boot_progress) node_boot_progress "$@" ;;
    up_rest) node_up_rest "$@" ;;
    reload) node_reload ;;
    reload_ensure) node_reload_ensure ;;
    busy) node_busy "$@" ;;
    server_stop_ensure) node_server_stop_ensure "$@" ;;
    repl_stop_ensure) node_repl_stop_ensure "$@" ;;
    repl) node_repl "$@" ;;
    hb_status) node_hb_status ;;
    server_pids) node_server_pids "$@" ;;
    exists) node_exists "$@" ;;
    keep_old) node_keep_old "$@" ;;
    move_back) node_move_back "$@" ;;
    clear) node_clear "$@" ;;
    remove) node_remove "$@" ;;
    apply_rows) node_apply_rows "$@" ;;
    old_copies) node_old_copies "$@" ;;
    rmdir_empty) rmdir "$1" 2>/dev/null; true ;;
    mkdir) node_mkdir "$@" ;;
    restore) node_restore "$@" ;;
    backup) node_backup "$@" ;;
    recv_size) node_recv_size "$@" ;;
    version) node_version ;;
    first_copylog) node_first_copylog "$@" ;;
    archive_info) node_archive_info "$@" ;;
    used_bytes) node_used_bytes "$@" ;;
    getent_ips) node_getent_ips "$@" ;;
    hosts_write) node_hosts_write "$@" ;;
    *) echo "unknown node action $action"; false ;;
  esac
}

# --------------------------------------------------------------------------- entry

# The command line is only this file's path and --node (it can be put in a ForceCommand or an allow list). The call comes on
# stdin: a line with the number of arguments, then the arguments each ended by a NUL ("--job" <uuid> <action>
# <args...>). For recv the file content follows.
node_main() {
  local n i a args=() action rc
  IFS= read -r n || { echo "@@BEGIN"; echo "no call on stdin"; echo "@@END 2"; return 2; }
  [[ $n =~ ^[0-9]{1,3}$ ]] && [ "$n" -ge 3 ] || { echo "@@BEGIN"; echo "bad call"; echo "@@END 2"; return 2; }
  for ((i = 0; i < n; i++)); do IFS= read -r -d '' a || break; args+=("$a"); done
  [ ${#args[@]} -eq "$n" ] && [ "${args[0]}" = --job ] && [[ ${args[1]} =~ ^[0-9a-f]{1,64}$ ]] \
    || { echo "@@BEGIN"; echo "bad call"; echo "@@END 2"; return 2; }
  JOB=${args[1]} action=${args[2]}
  args=("${args[@]:3}")
  echo "@@BEGIN"
  node_env_bootstrap || { echo "@@END 3"; return 3; }
  set_conf_files
  if ! allowed "$action" "${args[@]}"; then echo "not allowed: $action $(one_line "${args[*]}" | cut -c1-300)"; echo "@@END 4"; return 4; fi
  set -- "${args[@]}"
  case $action in
    recv) node_recv "$@" ;;
    *) node_dispatch "$action" "$@" </dev/null ;;
  esac
  rc=$?
  echo "@@END $rc"
  return $rc
}

node_main
exit $?
}
fi

# action_for <code>: what the user can do about an error (one table for the job and the ssh helper modes)
action_for() {
  case $1 in
    ok) echo "" ;;
    connection_lost) echo "Check the network and the node, then run again with the passwords" ;;
    invalid_request) echo "Correct what the message names, then start again" ;;
    no_ssh_config) echo "Log in to every node the job uses (each node's account and password), then start again" ;;
    ssh_failed) echo "Check the ssh message and the node's sshd settings" ;;
    local_ssh_missing) echo "Install the OpenSSH client (openssh-clients) on this server" ;;
    name_unresolved) echo "Register the node's name in /etc/hosts or DNS on this server" ;;
    port_refused) echo "Check that sshd runs on the node and that the port number is right" ;;
    port_timeout) echo "Check the firewall and the network path to the node" ;;
    hostkey_mismatch) echo "Find out why the node's host key changed, then confirm the fingerprint again" ;;
    no_password_auth) echo "Allow PasswordAuthentication or KbdInteractiveAuthentication in the node's sshd" ;;
    controlpath_too_long) echo "Install CUBRID under a shorter path" ;;
    login_timeout) echo "Find out why logins to the node are slow (sshd UseDNS, PAM), then try again" ;;
    account_no_shell|remote_shell_failed) echo "Check the account's login shell on the node" ;;
    cubrid_not_found) echo "Give the account that has CUBRID installed" ;;
    node_script_missing) echo "Install a CUBRID package that has ha_task.sh in \$CUBRID/share/scripts/ha on the node" ;;
    version_mismatch) echo "Install the same CUBRID version on every node" ;;
    node_script_tampered) echo "Install the same CUBRID package on the node as on this server; if it is the same already, put back the package's ha_task.sh there and find out who changed it" ;;
    node_script_unsafe) echo "Make the node script and its folders owned by the node's account or root, with no group or other write permission" ;;
    new_node_in_ha) echo "Use a server without HA settings as a new node" ;;
    db_path_conflict) echo "Give the database a folder of its own" ;;
    port_mismatch) echo "Use the same cubrid_port_id on every node" ;;
    job_dir_no_room) echo "Free room on the disk of \$CUBRID/tmp/ha_add_nodes on this server (at least 64 MB: the folders of old ended jobs there can go, and a backup folder on the same disk may be the cause), or make it writable again, then try again (nothing was changed)" ;;
    state_write_failed) echo "Free room on the disk of \$CUBRID/tmp/ha_add_nodes on this server (or make it writable again), then roll this job back (nothing was undone)" ;;
    abandon_node_alive) echo "The node is up: give its account and roll back without abandoning it, so that its settings are put back too; if only this server does not reach it, check the network between this server and it" ;;
    abandon_node_unchecked) echo "Give the node's address so that this server can check that it is gone, or confirm abandoning it without the check" ;;
    sa_utility_running) echo "Wait until the listed stand-alone utilities (loaddb, compactdb, restoredb, csql -S, ...) end, or stop them, then run again: the job stops and starts those databases" ;;
    port_blocked) echo "Open the listed ports (port_blocked: from -> to, protocol, port) in the firewalls between the nodes: TCP cubrid_port_id both ways between the new node and the others, UDP ha_port_id both ways between every node; then run again" ;;
    slave_db_running) echo "Stop the database on the new node" ;;
    cancelled) echo "Cancelled: nothing was undone; see the changes so far, then roll the job back (action rollback)" ;;
    hosts_unresolved) echo "Give the address of each name marked unresolved (the node's IP, or a hosts entry), then run again" ;;
    hosts_inconsistent) echo "The nodes have different addresses for a name: give the right one with the request, then run again" ;;
    hosts_conflict) echo "A node's cubrid_hosts.conf has the name with another address, or the address under another name: fix that file (or the address given), then run again" ;;
    hosts_loopback) echo "A name has only a loopback address (127.x) on the nodes: give its real address (the node's IP, or a hosts entry), then run again" ;;
    hosts_ip_shared) echo "Two names have the same address, and cubrid_hosts.conf keeps one name per address: give each name its own address, then run again" ;;
    hosts_invalid) echo "A name cannot go into cubrid_hosts.conf (letters, digits, '-' and '.'): rename the node" ;;
    name_pretest_failed) echo "CUBRID on that node could not use the new cubrid_hosts.conf (both files were put back): check the message and the node's name settings" ;;
    archive_gone) echo "Raise log_max_archives on the master (or set force_remove_log_archives=no there), then run again: a new backup is taken" ;;
    command_failed) echo "See the command and its message on the node" ;;
    transfer_failed) echo "Check the network and the room on the receiving node" ;;
    precheck_failed) echo "See the message" ;;
    node_env_mismatch) echo "Run CUBRID on every node with the same account, \$CUBRID, \$CUBRID_DATABASES, \$HOME and replication log folder (ha_copy_log_base) as this server; nodes that differ are not supported" ;;
    no_room) echo "Make room on that node or give another folder (backup_path / remote_backup_path)" ;;
    not_writable) echo "Give the account write permission there or another folder" ;;
    no_response) echo "Check on the node whether the command still runs" ;;
    no_answer) echo "Check the network and the node" ;;
    unreachable) echo "Check that the node is up and that its sshd answers this server, then run again" ;;
    master_changed) echo "The master changed during the job (failover or restart): check the HA group" ;;
    repl_not_verified) echo "The new node does not copy or apply the master's log: check its heartbeat status and the copylogdb and applylogdb error logs in \$CUBRID/log, then roll back or start replication there" ;;
    repl_not_caught_up) echo "The new node copies but did not catch up in time: check the network and the copylogdb and applylogdb error logs in \$CUBRID/log, then roll back, or check again later with a longer repl_verify_sec" ;;
    nodes_not_seen) echo "Nodes of the group do not hear each other's heartbeat (nodes_not_seen: who does not see whom): open UDP ha_port_id both ways between those nodes (a firewall, or a network cut between the nodes only; this server reaches each of them), check with cubrid heartbeat status on each, then roll this job back" ;;
    verify_failed) echo "Check the firewall (ha_port_id UDP, cubrid_port_id TCP) and the HA status of the nodes" ;;
    copy_log_path_mismatch) echo "Give the new nodes the same replication log folder as this server (repl_log_home), or run the job on the master" ;;
    master_start_stalled) echo "Another node tried to become the master while the old master was starting after the full restart: the nodes started with it were stopped and the others were not started (see the message). Check the HA status and logs of the nodes. Do not start another node first (it would become the master); after the fix roll this job back (it starts the old master first), or start the old master, then the others" ;;
    confirm_master_restart) echo "Confirm that the running databases of this server restart (confirm_master_restart), then run again" ;;
    confirm_other_db_restart) echo "Confirm that the databases of this server that stay single but run restart too (confirm_other_db_restart), then run again" ;;
    confirm_new_node_db_restart) echo "Confirm that the other databases running on the new node restart (confirm_new_node_db_restart), then run again" ;;
    not_success_job) echo "Nothing to remove: only a job that ended successfully kept old databases aside" ;;
    internal) echo "An error of ha_task.sh itself: keep the job folder and report it" ;;
    confirm_full_restart) echo "Confirm the full restart of the HA group (confirm_full_restart), then run again" ;;
    restart_needed_for_names) echo "Run again with HA started, and confirm the full restart of the HA group (confirm_full_restart): every node stops, then they start from the master, which reads the new names before the new node's first log copy" ;;
    master_not_active) echo "Check the HA status: every database has to be active on the master" ;;
    old_records_in_use) echo "${STALE_ACTION:-Stop the replication of the earlier node of that name on the node (cubrid heartbeat repl stop <node> while it is still in ha_node_list, then take it out and cubrid heartbeat reload), then run again}" ;;
    confirm_old_records_removal) echo "See old_records in the plan: an earlier node of the same name left them on these nodes. Confirm their removal (it follows the manual's steps for removing a slave: the log copy folder, then the applied position with csql --sysadm, on a slave or replica with --write-on-standby too), then run again with the dba password of each database in dba_password_needed" ;;
    dba_password_needed) echo "Give the dba password of each database in the plan's dba_password_needed (an empty one when dba has none)" ;;
    dba_login_failed) echo "Check the dba password of that database (nothing was removed; the job does not try again)" ;;
    changed_after_job) echo "Files this job changed were changed again after it (changed_files: host:path): putting back the copies from before the job would lose those changes. Look at them first; then roll back again with overwrite_changed (each such file is kept as <file>.changed.<tag> before the copy from before the job is put back; take the wanted changes from there afterwards), or edit them back to what the job left and roll back again" ;;
    old_records_failed) echo "See the message: on that node remove what is left by hand (the folder, then DELETE FROM the apply info table WHERE copied_log_path = the path, with csql --sysadm, on a slave or replica with --write-on-standby too), then run again" ;;
    no_pty_tool) echo "Install the script command (util-linux) on this server: csql asks for the dba password only on a terminal, and script gives it one" ;;
    earlier_command_running) echo "Wait until that command ends on the node (see the earlier job's report), then run again" ;;
    no_reference_hash) echo "Run it from the manager (it gives the reference hash)" ;;
    config_edit_failed) echo "Check the setting files and the room on the node" ;;
    rollback_incomplete) echo "See unrestored for what is left: fix the cause on its node, then roll this job back again" ;;
    rollback_cancelled) echo "The rollback was cancelled: what is in rollback_remaining was not undone. Roll this job back again to go on (what was undone is skipped)" ;;
    busy) echo "Open the job named in lock_owner (or in the message) and wait until it ends; then run again" ;;
    undo_write_failed) echo "Make room for the job folder on this server; the list of changes may be incomplete (nothing was changed after the undo log stopped being written)" ;;
    *) echo "See the message" ;;
  esac
}

# =========================================================================== ssh helper modes
# The manager's ssh logins, the parts without a password, called through the descriptor the manager hashed. Neither
# takes the lock or writes a job file; both print one JSON object.
#   ha_task.sh --ssh-prepare --job-dir <dir> --run <hex8> --control-dir <dir>
#     before the logins of every action. stdin: a line per node, <host> TAB <target> TAB <port> TAB <user> TAB
#     <confirmed fingerprint, or nothing>. Per node: the host keys (no login), the confirmed one pinned in
#     <dir>/known_hosts.<run>.<i>, the login method sshd allows; then the run's ssh settings <dir>/ssh_config.<run>
#     (a Host block per node that is ok, ControlPath <control dir>/<i>; <i> counts the lines from 0).
#     exit 0: every node is ok, 1: a node is not, 2: a wrong call or this server cannot (code says which)
#   ha_task.sh --ssh-classify --host <host> --port <port>
#     the error code of a failed ssh call, from what ssh printed (stdin; no password in it). exit 0
if [ "${1:-}" = --ssh-prepare ] || [ "${1:-}" = --ssh-classify ]; then
{
# nothing that changes how ssh asks or what it reaches; ssh's messages in English (they are matched below)
unset SSH_ASKPASS SSH_ASKPASS_REQUIRE SSH_AUTH_SOCK DISPLAY HA_ASKPASS_FIFO HA_TASK_MODE LANG LANGUAGE
export LC_ALL=C
umask 077

sh_json() {
  local s=$1
  s=${s//\\/\\\\}; s=${s//\"/\\\"}; s=${s//$'\t'/\\t}; s=${s//$'\n'/\\n}; s=${s//$'\r'/\\r}
  printf '"%s"' "$(printf '%s' "$s" | tr '\001-\037' ' ')"
}

# the last line with something on it, one line, at most 300 bytes
sh_last_line() {
  printf '%s\n' "$1" | tr '\001-\011\013-\037' ' ' | sed 's/^ *//; s/ *$//; /^$/d' | tail -n 1 | cut -c1-300
}

# an ssh failure before the login, by what ssh printed: SC_CODE, SC_MSG
sh_classify() {
  local h=$1 p=$2 e=$3 l
  case $e in
    *"Could not resolve hostname"*) SC_CODE=name_unresolved SC_MSG="$h: the name cannot be resolved on this server" ;;
    *"Connection refused"*) SC_CODE=port_refused SC_MSG="$h: connection refused on port $p" ;;
    *"timed out"*|*"No route to host"*|*"Network is unreachable"*) SC_CODE=port_timeout SC_MSG="$h: no answer on port $p" ;;
    *"Host key verification failed"*|*"HOST IDENTIFICATION HAS CHANGED"*|*"host key is known"*)
      SC_CODE=hostkey_mismatch SC_MSG="$h: the host key is not the confirmed one any more" ;;
    *) l=$(sh_last_line "$e"); SC_CODE=ssh_failed SC_MSG="$h: ${l:-ssh ended without a message}" ;;
  esac
}

sh_name() { [[ $1 =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,254}$ ]]; }
sh_port() { [[ $1 =~ ^[0-9]{1,5}$ ]] && [ "$((10#$1))" -ge 1 ] && [ "$((10#$1))" -le 65535 ]; }

if [ "$1" = --ssh-classify ]; then
  shift
  sh_h="" sh_p=""
  while [ $# -gt 0 ]; do
    case $1 in
      --host) [ $# -ge 2 ] && [ -z "$sh_h" ] || break; sh_h=$2; shift 2 ;;
      --port) [ $# -ge 2 ] && [ -z "$sh_p" ] || break; sh_p=$2; shift 2 ;;
      *) break ;;
    esac
  done
  if [ $# -gt 0 ] || ! sh_name "$sh_h" || ! sh_port "$sh_p"; then
    printf '{ "node": %s, "code": "invalid_request", "message": "usage: --ssh-classify --host <host> --port <port>", "action": "" }\n' \
      "$(sh_json "$sh_h")"
    exit 2
  fi
  sh_classify "$sh_h" "$((10#$sh_p))" "$(head -c 1048576)"
  printf '{ "node": %s, "code": %s, "message": %s, "action": %s }\n' "$(sh_json "$sh_h")" "$(sh_json "$SC_CODE")" \
    "$(sh_json "$SC_MSG")" "$(sh_json "$(action_for "$SC_CODE")")"
  exit 0
fi

# ---- --ssh-prepare
shift
SP_DIR="" SP_RUN="" SP_CTL=""
sp_out() {
  # sp_out <code> <message> <exit>: this server cannot, no node was tried
  printf '{ "interface": "1.0", "result": "fail", "code": %s, "message": %s, "config": "", "nodes": [] }\n' \
    "$(sh_json "$1")" "$(sh_json "$2")"
  exit "$3"
}
while [ $# -gt 0 ]; do
  case $1 in
    --job-dir) [ $# -ge 2 ] && [ -z "$SP_DIR" ] || break; SP_DIR=$2; shift 2 ;;
    --run) [ $# -ge 2 ] && [ -z "$SP_RUN" ] || break; SP_RUN=$2; shift 2 ;;
    --control-dir) [ $# -ge 2 ] && [ -z "$SP_CTL" ] || break; SP_CTL=$2; shift 2 ;;
    *) break ;;
  esac
done
if [ $# -gt 0 ] || [[ ! $SP_DIR =~ ^/[A-Za-z0-9._/-]+$ ]] || [ ! -d "$SP_DIR" ] || [[ ! $SP_RUN =~ ^[0-9a-f]{8}$ ]] \
  || [[ ! $SP_CTL =~ ^/[A-Za-z0-9._/-]+$ ]]; then
  sp_out invalid_request "usage: --ssh-prepare --job-dir <dir> --run <8 hex digits> --control-dir <dir>" 2
fi

# the tools (the job needs setsid too)
sp_find() {
  local d
  for d in /usr/bin /bin /usr/local/bin /usr/sbin; do
    [ -x "$d/$1" ] && { printf '%s' "$d/$1"; return 0; }
  done
  return 1
}
SP_SSH=$(sp_find ssh) SP_KEYSCAN=$(sp_find ssh-keyscan)
sp_missing=""
for t in ssh ssh-keyscan setsid; do sp_find "$t" >/dev/null || sp_missing="${sp_missing:+$sp_missing }$t"; done
[ -z "$sp_missing" ] || sp_out local_ssh_missing "this server has no $sp_missing" 2

# the nodes
SP_H=() SP_T=() SP_P=() SP_U=() SP_W=()
sp_n=0
while IFS= read -r sp_line || [ -n "$sp_line" ]; do
  IFS=$'\t' read -r h t p u w x <<< "$sp_line"
  sp_n=$((sp_n + 1))
  if ! sh_name "$h" || ! sh_name "$t" || ! sh_port "$p" || ! sh_name "$u" || [ -n "$x" ] \
    || { [ -n "$w" ] && [[ ! $w =~ ^SHA256:[A-Za-z0-9+/]{1,73}$ ]]; }; then
    sp_out invalid_request "line $sp_n of the nodes is not <host> TAB <target> TAB <port> TAB <user> TAB [<SHA256:fingerprint>]" 2
  fi
  SP_H+=("$h") SP_T+=("$t") SP_P+=("$((10#$p))") SP_U+=("$u") SP_W+=("$w")
done

# The settings every ssh call of a run starts from (-F): the account's ~/.ssh/config is not read, the system's settings
# (crypto policies) still are, after ours - the first value of a setting wins. Every way to log in is off: a command that
# finds its ControlMaster gone ends with 255 instead of trying a login of its own.
sp_common() {
  local sys=/etc/ssh/ssh_config st
  printf '%s\n' "Host *" "  IgnoreUnknown ChallengeResponseAuthentication" "  LogLevel INFO" "  CanonicalizeHostname no" \
    "  ControlMaster no" "  BatchMode yes" "  PubkeyAuthentication no" "  GSSAPIAuthentication no" "  HostbasedAuthentication no" \
    "  PasswordAuthentication no" "  KbdInteractiveAuthentication no" "  ChallengeResponseAuthentication no" "  ProxyJump none" \
    "  StrictHostKeyChecking yes" "  GlobalKnownHostsFile /dev/null" "  UpdateHostKeys no" "  CheckHostIP no" "  ConnectTimeout 10" \
    "  ServerAliveInterval 15" "  ServerAliveCountMax 12" "  ForwardAgent no" "  ForwardX11 no" "  ClearAllForwardings yes" \
    "  EscapeChar none"
  # ssh refuses a settings file that includes a file it cannot read, or one that others can write: a system file in
  # such a state is left out (its settings are then not applied) rather than failing every call
  st=$(stat -L -c '%u %a' "$sys" 2>/dev/null) || return 0
  [ -f "$sys" ] && [ -r "$sys" ] || return 0
  set -- $st
  { [ "$1" = 0 ] || [ "$1" = "$(id -u)" ]; } && [ $((8#$2 & 8#022)) -eq 0 ] || return 0
  echo "Include $sys"
}
sp_write() {
  # sp_write <file> <text>: through a temporary file (a reader never sees half of it)
  printf '%s' "$2" > "$1.tmp" && mv -f -- "$1.tmp" "$1" || { rm -f -- "$1.tmp"; return 1; }
}
SP_CFG=$SP_DIR/ssh_config.$SP_RUN
SP_COMMON=$(sp_common)$'\n'
sp_write "$SP_CFG" "$SP_COMMON" || sp_out ssh_failed "cannot write $SP_CFG" 2

# The host key algorithms this server's ssh settings allow (the system's crypto policy comes in through the settings
# file). An empty list when ssh does not tell: then nothing is left out. ssh cannot read the settings at all: no ssh call
# of the run would work.
if ! sp_g=$(timeout 5 "$SP_SSH" -F "$SP_CFG" -G ha_node </dev/null 2>"$SP_DIR/prep.$SP_RUN.err"); then
  sp_e=$(cat "$SP_DIR/prep.$SP_RUN.err" 2>/dev/null); rm -f -- "$SP_DIR/prep.$SP_RUN.err"
  sp_out ssh_failed "this server's ssh settings cannot be read: $(sh_last_line "$sp_e")" 2
fi
rm -f -- "$SP_DIR/prep.$SP_RUN.err"
SP_ALLOWED=()
sp_a=$(printf '%s\n' "$sp_g" | sed -n 's/^hostkeyalgorithms //p' | head -n 1)
if [ -n "$sp_a" ]; then
  IFS=, read -r -a SP_ALLOWED <<< "$sp_a"
  for a in "${SP_ALLOWED[@]}"; do
    case $a in ""|+*|-*|^*) SP_ALLOWED=(); break ;; esac
  done
fi
SP_FIPS=no
[ "$(cat /proc/sys/crypto/fips_enabled 2>/dev/null)" = 1 ] && SP_FIPS=yes
# every step has its own limit (keys 12 s, methods 12 s); the whole stays under the minute a screen waits for an answer
SP_END=$(( $(date +%s) + 55 ))
sp_limit() {
  local l=$(( SP_END - $(date +%s) ))
  [ $l -gt 12 ] && l=12
  [ $l -lt 1 ] && l=1
  echo $l
}

# "SHA256:<base64 without padding>" of a public key given in base64, as ssh-keygen -l prints it
sp_fp() {
  local b=$1 hex
  [ -n "$b" ] && [ $(( ${#b} % 4 )) -eq 0 ] && [ ${#b} -le 16384 ] || return 1
  hex=$(printf '%s' "$b" | base64 -d 2>/dev/null | sha256sum; exit "${PIPESTATUS[1]}") || return 1
  hex=${hex%% *}
  printf 'SHA256:%s' "$(printf "$(printf '%s' "$hex" | sed 's/../\\x&/g')" | base64 -w0 | tr -d '=')"
}

# the signature algorithms ssh is held to for one host key type, out of what this server allows; "" when this server's
# ssh cannot use the type (a FIPS system has no ed25519)
sp_alg_for() {
  local t=$1 m a out="" ok
  [ "$t" = ssh-ed25519 ] && [ $SP_FIPS = yes ] && return 0
  local mine=("$t")
  [ "$t" = ssh-rsa ] && mine=(rsa-sha2-512 rsa-sha2-256)
  for m in "${mine[@]}"; do
    ok=no
    [ ${#SP_ALLOWED[@]} -eq 0 ] && ok=yes
    for a in "${SP_ALLOWED[@]}"; do [ "$a" = "$m" ] && ok=yes; done
    [ $ok = yes ] && out=${out:+$out,}$m
  done
  printf '%s' "$out"
}

sp_rank() {
  case $1 in ssh-ed25519) echo 0 ;; ecdsa-*) echo 1 ;; ssh-rsa) echo 2 ;; *) echo 3 ;; esac
}

# One node, in a subshell of its own: prints its JSON object; a node that is ok also gets its Host block into
# <dir>/prep.<run>.<i>.cfg
sp_node() {
  local i=$1 h=${SP_H[$1]} t=${SP_T[$1]} p=${SP_P[$1]} u=${SP_U[$1]} want=${SP_W[$1]}
  local code=ok msg="" ktype="" kfp="" kb="" auth="" alias="" alg="" kh="" ctl=$SP_CTL/$i
  local KT=() KB=() KF=() out err rc spec ty b f k have best=-1 match=-1 types="" list
  fail() { code=$1 msg="$h: $2"; }
  scan() {
    out=$(timeout "$(sp_limit)" "$SP_KEYSCAN" -T 10 -p "$p" "$t" </dev/null 2>/dev/null)
    while read -r spec ty b _; do
      [ -n "$spec" ] && [ "${spec#\#}" = "$spec" ] && [ -n "$b" ] || continue
      f=$(sp_fp "$b") || continue
      have=no
      for k in "${!KT[@]}"; do [ "${KT[$k]}" = "$ty" ] && [ "${KF[$k]}" = "$f" ] && have=yes; done
      [ $have = yes ] || { KT+=("$ty") KB+=("$b") KF+=("$f"); }
    done <<< "$out"
  }
  # a unix socket path holds 108 bytes, and ssh adds a 17 character suffix while it creates the socket
  if [ $(( ${#ctl} + 17 )) -ge 108 ]; then
    fail controlpath_too_long "$ctl is too long for a socket"
  elif ! getent ahosts "$t" >/dev/null 2>&1; then
    fail name_unresolved "the name cannot be resolved on this server"
  fi
  if [ $code = ok ]; then
    scan
    if [ ${#KT[@]} -gt 0 ] && [ -n "$want" ]; then
      have=no
      for k in "${!KF[@]}"; do [ "${KF[$k]}" = "$want" ] && have=yes; done
      # one key type may have missed its answer: a key that is merely missing is not a changed key
      [ $have = yes ] || scan
    fi
    if [ ${#KT[@]} -eq 0 ]; then
      err=$(timeout 3 bash -c 'exec 3<>"/dev/tcp/$1/$2"' _ "$t" "$p" 2>&1); rc=$?
      if [ $rc -eq 0 ]; then
        fail ssh_failed "port $p answers, but no ssh host key came back"
      elif [[ $err == *refused* ]]; then
        fail port_refused "connection refused on port $p"
      else
        fail port_timeout "no answer on port $p"
      fi
    fi
  fi
  if [ $code = ok ]; then
    for k in "${!KT[@]}"; do
      types=${types:+$types, }${KT[$k]}
      if [ -n "$(sp_alg_for "${KT[$k]}")" ] && { [ $best -lt 0 ] || [ "$(sp_rank "${KT[$k]}")" -lt "$(sp_rank "${KT[$best]}")" ]; }; then
        best=$k
      fi
      [ "${KF[$k]}" = "$want" ] && match=$k
    done
    if [ $best -lt 0 ]; then
      fail ssh_failed "this server's ssh settings allow none of the node's host key types ($types)"
    elif [ -z "$want" ]; then
      ktype=${KT[$best]} kfp=${KF[$best]}
      code=hostkey_unknown msg="confirm the host key $kfp and check again with it"
    elif [ $match -lt 0 ]; then
      ktype=${KT[$best]} kfp=${KF[$best]}
      fail hostkey_mismatch "the host key is $kfp, not $want"
    else
      ktype=${KT[$match]} kfp=${KF[$match]} kb=${KB[$match]}
      alg=$(sp_alg_for "$ktype")
      kh=$SP_DIR/known_hosts.$SP_RUN.$i
      if [ -z "$alg" ]; then
        fail ssh_failed "the confirmed host key is $ktype, which this server's ssh settings do not allow; check the node again and confirm the key shown then"
      else
        # kept under a name of our own (HostKeyAlias), so nothing depends on how ssh spells a host and a port
        alias=$(printf '%s_%s' "$h" "$p" | tr 'A-Z' 'a-z')
        sp_write "$kh" "$alias $ktype $kb"$'\n' || fail ssh_failed "cannot write $kh"
      fi
    fi
  fi
  # which ways to log in the node's sshd allows for this account: a connection that tries none of them gets the list
  # from the server, nothing is counted as a failed login. password when it is allowed, else keyboard-interactive
  if [ $code = ok ]; then
    err=$(timeout "$(sp_limit)" "$SP_SSH" -F "$SP_CFG" -o ControlPath=none -o "UserKnownHostsFile=$kh" -o "HostKeyAlgorithms=$alg" \
      -o "HostKeyAlias=$alias" -p "$p" -l "$u" -T "$t" true </dev/null 2>&1 >/dev/null); rc=$?
    if [[ $err =~ Permission\ denied\ \(([^\)]*)\) ]]; then
      list=",${BASH_REMATCH[1]},"
      if [[ $list == *,password,* ]]; then
        auth=password
      elif [[ $list == *,keyboard-interactive,* ]]; then
        auth=keyboard-interactive
      else
        list=${list#,}
        fail no_password_auth "sshd allows only ${list%,} for $u"
      fi
    elif [ $rc -eq 0 ]; then
      fail no_password_auth "the node let $u in without any login; a password login is needed"
    elif [ $rc -eq 124 ]; then
      fail login_timeout "sshd did not answer in time (step: reading the allowed login methods)"
    else
      sh_classify "$h" "$p" "$err"
      code=$SC_CODE msg=$SC_MSG
    fi
  fi
  if [ $code = ok ]; then
    sp_write "$SP_DIR/prep.$SP_RUN.$i.cfg" "Host $h"$'\n'"  HostName $t"$'\n'"  Port $p"$'\n'"  User $u"$'\n'"  ControlPath $ctl"$'\n'"  UserKnownHostsFile $kh"$'\n'"  HostKeyAlgorithms $alg"$'\n'"  HostKeyAlias $alias"$'\n' \
      || { fail ssh_failed "cannot write $SP_DIR/prep.$SP_RUN.$i.cfg"; }
  fi
  local keys=""
  for k in "${!KT[@]}"; do
    keys="${keys:+$keys, }{ \"type\": $(sh_json "${KT[$k]}"), \"sha256\": $(sh_json "${KF[$k]}") }"
  done
  printf '{ "host": %s, "target": %s, "port": %s, "user": %s, "code": %s, "message": %s, "action": %s, ' \
    "$(sh_json "$h")" "$(sh_json "$t")" "$(sh_json "$p")" "$(sh_json "$u")" "$(sh_json "$code")" "$(sh_json "$msg")" \
    "$(sh_json "$(action_for "$code")")"
  printf '"hostkey_type": %s, "hostkey_sha256": %s, "hostkeys": [%s], "auth": %s, "alias": %s, "alg": %s, "known_hosts": %s, "control_path": %s }' \
    "$(sh_json "$ktype")" "$(sh_json "$kfp")" "$keys" "$(sh_json "$auth")" "$(sh_json "$alias")" "$(sh_json "$alg")" \
    "$(sh_json "$kh")" "$(sh_json "$ctl")"
}

# the nodes side by side
sp_pids=()
for i in "${!SP_H[@]}"; do
  rm -f -- "$SP_DIR/prep.$SP_RUN.$i" "$SP_DIR/prep.$SP_RUN.$i.cfg"
  sp_node "$i" > "$SP_DIR/prep.$SP_RUN.$i" &
  sp_pids+=($!)
done
for pid in "${sp_pids[@]}"; do wait "$pid"; done
sp_nodes="" sp_blocks="" sp_all=yes
for i in "${!SP_H[@]}"; do
  sp_j=$(cat "$SP_DIR/prep.$SP_RUN.$i" 2>/dev/null)
  if [ -f "$SP_DIR/prep.$SP_RUN.$i.cfg" ]; then
    sp_blocks+=$(cat "$SP_DIR/prep.$SP_RUN.$i.cfg")$'\n'
  else
    sp_all=no
  fi
  if [ -z "$sp_j" ]; then
    sp_all=no
    sp_j="{ \"host\": $(sh_json "${SP_H[$i]}"), \"target\": $(sh_json "${SP_T[$i]}"), \"port\": $(sh_json "${SP_P[$i]}"), \"user\": $(sh_json "${SP_U[$i]}"), \"code\": \"ssh_failed\", \"message\": $(sh_json "${SP_H[$i]}: the check of the node ended without a result"), \"action\": $(sh_json "$(action_for ssh_failed)"), \"hostkey_type\": \"\", \"hostkey_sha256\": \"\", \"hostkeys\": [], \"auth\": \"\", \"alias\": \"\", \"alg\": \"\", \"known_hosts\": \"\", \"control_path\": \"\" }"
  fi
  sp_nodes="${sp_nodes:+$sp_nodes, }$sp_j"
  rm -f -- "$SP_DIR/prep.$SP_RUN.$i" "$SP_DIR/prep.$SP_RUN.$i.cfg"
done
if ! sp_write "$SP_CFG" "# written for one run of ha_task.sh; it holds no secret"$'\n'"$sp_blocks$SP_COMMON"; then
  sp_out ssh_failed "cannot write $SP_CFG" 2
fi
printf '{ "interface": "1.0", "result": %s, "code": "", "message": "", "config": %s, "nodes": [%s] }\n' \
  "$(sh_json "$([ $sp_all = yes ] && echo ok || echo fail)")" "$(sh_json "$SP_CFG")" "$sp_nodes"
[ $sp_all = yes ]
exit $?
}
fi

# =========================================================================== status.json
# status_json_write <job dir>: status.json of the job (the manager answers status with it), made from the job file and
# the state files with the fields, names and types the manager's status answered with before. Written to a temporary
# file and renamed. The job writes it with every job file and state file it writes, the watch after it marks a killed
# job. A write that fails leaves the last one (the job file stays the record of the status)
sj_s() {   # SJ: <value> as a JSON string (other control characters dropped)
  local v=$1
  v=${v//\\/\\\\}; v=${v//\"/\\\"}; v=${v//$'\n'/\\n}; v=${v//$'\t'/\\t}; v=${v//$'\r'/\\r}; v=${v//[[:cntrl:]]/}
  SJ="\"$v\""
}
sj_i() {   # SJ: the leading integer of <value>, 0 when it has none
  if [[ $1 =~ ^[[:space:]]*(-?)0*([0-9]+) ]]; then SJ="${BASH_REMATCH[1]}${BASH_REMATCH[2]}"; [ "$SJ" = -0 ] && SJ=0; else SJ=0; fi
}
sj_split() {   # SF: the fields of <line> split at <separator>, empty ones kept
  local sep=$1 l=$2
  SF=()
  while :; do SF+=("${l%%"$sep"*}"); [[ $l == *"$sep"* ]] || break; l=${l#*"$sep"}; done
}
sj_words() {   # SJ: the words of <value> as a JSON array of strings
  local w o="" a=()
  read -ra a <<< "$1"
  for w in "${a[@]}"; do sj_s "$w"; o+="${o:+,}$SJ"; done
  SJ="[$o]"
}
sj_kv() { sj_s "${2-}"; SJO+=",\"$1\":$SJ"; }     # sj_kv <key> <value>: a string field
sj_ki() { sj_i "${2-}"; SJO+=",\"$1\":$SJ"; }     # sj_ki <key> <value>: an integer field
sj_kb() { if [ "${2-}" = "$3" ]; then SJO+=",\"$1\":true"; else SJO+=",\"$1\":false"; fi; }   # sj_kb <key> <value> <true value>
status_json_write() {
  local d=$1 kvl st ea u node kind path e o line cur=0 fp=0 n=0 SJ SJO="" SF=() steps="" sid=() snode=() sdb=() r
  local -A J=()
  [ -n "$d" ] && [ -f "$d/job" ] || return 0
  while IFS= read -r kvl || [ -n "$kvl" ]; do [[ $kvl == *=* ]] && J[${kvl%%=*}]=${kvl#*=}; done < "$d/job"
  st=${J[status]:-}
  ea=${J[error_action]:-}
  [ -z "$ea" ] && [ -n "${J[error]:-}" ] && ea=$(action_for "${J[error]}")
  sj_s "$INTERFACE_VERSION"; SJO="{\"interface\":$SJ"
  sj_kv uuid "${J[uuid]:-${d##*/}}"; sj_kv action "${J[action]:-}"; sj_kv job "${J[job]:-}"; sj_kv job_status "$st"
  if [ "$st" = interrupted ]; then sj_kv phase done; else sj_kv phase "${J[phase]:-}"; fi
  sj_ki case "${J[case]:-}"; sj_kv error "${J[error]:-}"; sj_kv message "${J[message]:-}"; sj_kv error_action "$ea"
  sj_kv detail "${J[detail]:-}"
  if [ "$st" = rollback_blocked ]; then
    sj_kv blocked_node "${J[blocked_node]:-}"; sj_kv blocked_command "${J[blocked_command]:-}"; sj_kv blocked_reason "${J[blocked_reason]:-}"
  fi
  if [ -n "${J[rollback_failed_node]:-}" ]; then
    sj_kv rollback_failed_node "${J[rollback_failed_node]}"; sj_kv rollback_failed_command "${J[rollback_failed_command]:-}"
    sj_kv rollback_failed_output "${J[rollback_failed_output]:-}"
  fi
  sj_ki started_at "${J[started_at]:-}"; sj_ki ended_at "${J[ended_at]:-}"
  [ -n "${J[downtime_sec]:-}" ] && sj_ki downtime_sec "${J[downtime_sec]}"
  [ -n "${J[full_downtime_sec]:-}" ] && sj_ki full_restart_downtime_sec "${J[full_downtime_sec]}"
  # what the running job waits for without a time limit, and since when (epoch: the screen counts from the manager's now)
  if [ "$st" = running ] && [ -n "${J[waiting_for]:-}" ]; then
    sj_kv waiting_for "${J[waiting_for]}"; sj_kv waiting_node "${J[waiting_node]:-}"; sj_ki waiting_since "${J[waiting_since]:-}"
    sj_kv boot_state "${J[boot_state]:-}"
    if [ -n "${J[recovery_percent]:-}" ]; then sj_ki recovery_percent "${J[recovery_percent]}"; sj_kv recovery_phase "${J[recovery_phase]:-}"; fi
  fi
  sj_kv left_starting "${J[left_starting]:-}"
  if [ -n "${J[rollback_stopped_node]:-}" ] || [ -n "${J[rollback_remaining]:-}" ]; then
    sj_kv rollback_stopped_step "${J[rollback_stopped_step]:-}"; sj_kv rollback_stopped_node "${J[rollback_stopped_node]:-}"
    sj_kv rollback_remaining "${J[rollback_remaining]:-}"; sj_kv rollback_left_starting "${J[rollback_left_starting]:-}"
  fi
  sj_words "${J[db_names]:-}"; SJO+=",\"db_names\":$SJ"
  sj_words "${J[kept]:-}"; SJO+=",\"kept_db_paths\":$SJ"
  # "<node> <kind> <path>" entries, ";" between them
  for r in unrestored:unrestored abandoned:abandoned_actions; do
    o=""
    sj_split ';' "${J[${r#*:}]:-}"
    for u in "${SF[@]}"; do
      read -r node kind path <<< "$u"
      [ -n "$node" ] || continue
      sj_s "$node"; e="{\"node\":$SJ"; sj_s "$kind"; e+=",\"kind\":$SJ"; sj_s "$path"; o+="${o:+,}$e,\"path\":$SJ}"
    done
    SJO+=",\"${r%%:*}\":[$o]"
  done
  sj_words "${J[abandoned_nodes]:-}"; SJO+=",\"abandoned_nodes\":$SJ"
  o=""
  if [ -f "$d/preflight_failures" ]; then
    while IFS= read -r line || [ -n "$line" ]; do
      sj_split $'\t' "$line"; [ ${#SF[@]} -ge 4 ] || continue
      sj_s "${SF[0]}"; e="{\"node\":$SJ"; sj_s "${SF[1]}"; e+=",\"path\":$SJ"; sj_s "${SF[2]}"; e+=",\"reason\":$SJ"
      sj_s "${SF[3]}"; o+="${o:+,}$e,\"detail\":$SJ}"
    done < "$d/preflight_failures"
  fi
  SJO+=",\"preflight_failures\":[$o]"
  o=""
  if [ -f "$d/restart_pending" ]; then
    while IFS= read -r line || [ -n "$line" ]; do
      sj_split $'\t' "$line"; [ ${#SF[@]} -ge 2 ] && [ -n "${SF[0]}" ] || continue
      sj_s "${SF[0]}"; e="{\"host\":$SJ"; path=${SF[2]-}
      sj_split ',' "${SF[1]}"; kind=""; for u in "${SF[@]}"; do sj_s "$u"; kind+="${kind:+,}$SJ"; done
      sj_s "$path"; o+="${o:+,}$e,\"reasons\":[$kind],\"detail\":$SJ}"
    done < "$d/restart_pending"
  fi
  SJO+=",\"restart_pending\":[$o]"
  o=""
  if [ -f "$d/node_checks" ]; then
    while IFS= read -r line || [ -n "$line" ]; do
      sj_split $'\t' "$line"; [ ${#SF[@]} -ge 2 ] && [ -n "${SF[0]}" ] || continue
      sj_s "${SF[0]}"; e="{\"node\":$SJ"; sj_s "${SF[1]}"; e+=",\"code\":$SJ"; sj_s "${SF[2]-}"; e+=",\"message\":$SJ"
      sj_s "${SF[3]-}"; o+="${o:+,}$e,\"action\":$SJ}"
    done < "$d/node_checks"
  fi
  SJO+=",\"node_checks\":[$o]"
  o=""
  if [ -f "$d/repl_checks" ]; then
    while IFS= read -r line || [ -n "$line" ]; do
      sj_split $'\t' "$line"; [ ${#SF[@]} -ge 9 ] && [ -n "${SF[0]}" ] || continue
      sj_s "${SF[0]}"; e="{\"node\":$SJ"; sj_s "${SF[1]}"; e+=",\"db_name\":$SJ"
      if [ "${SF[2]}" = yes ]; then e+=",\"replication_verified\":true"; else e+=",\"replication_verified\":false"; fi
      sj_s "${SF[3]}"; e+=",\"master_eof_lsa\":$SJ"; sj_s "${SF[4]}"; e+=",\"copied_append_lsa\":$SJ"
      sj_s "${SF[5]}"; e+=",\"applied_final_lsa\":$SJ"; sj_s "${SF[6]}"; e+=",\"copy_delay_pages\":$SJ"
      sj_s "${SF[7]}"; e+=",\"apply_delay_pages\":$SJ"; sj_s "${SF[8]}"; e+=",\"message\":$SJ"
      sj_s "${SF[9]-}"; e+=",\"target_lsa\":$SJ"; sj_s "${SF[10]-}"; o+="${o:+,}$e,\"basis\":$SJ}"
    done < "$d/repl_checks"
  fi
  SJO+=",\"replication_checks\":[$o]"
  sj_words "${J[lost_nodes]:-}"; SJO+=",\"lost_nodes\":$SJ"
  if [ -n "${J[error]:-}" ] || [ -n "${J[fail_step]:-}" ]; then
    sj_i "${J[fail_no]:-}"; e="{\"no\":$SJ"; sj_s "${J[fail_stage]:-}"; e+=",\"stage\":$SJ"; sj_s "${J[fail_step]:-}"; e+=",\"step\":$SJ"
    sj_s "${J[fail_node]:-}"; e+=",\"node\":$SJ"; sj_s "${J[fail_command]:-}"; e+=",\"command\":$SJ"
    sj_s "${J[error]:-}"; e+=",\"cause\":$SJ"; sj_s "${J[fail_stderr]:-}"; e+=",\"stderr\":$SJ"; sj_s "$ea"
    SJO+=",\"failure\":$e,\"action\":$SJ}"
  fi
  sj_kv undone "${J[undone]:-}"; sj_kb group_down "${J[group_down]:-}" yes
  sj_kv auto_rollback "${J[auto_rollback]:-}"; sj_kv auto_rollback_result "${J[auto_rollback_result]:-}"
  sj_kv auto_rollback_note "${J[auto_rollback_note]:-}"
  # old_records "node:role:db:host:folder:folder_exists:copied_log_path:replication_running", ";" between them
  o=""
  sj_split ';' "${J[old_records]:-}"
  for u in "${SF[@]}"; do
    sj_split ':' "$u"; [ ${#SF[@]} -eq 8 ] && [ -n "${SF[0]}" ] || continue
    sj_s "${SF[0]}"; e="{\"node\":$SJ"; sj_s "${SF[1]}"; e+=",\"role\":$SJ"; sj_s "${SF[2]}"; e+=",\"db\":$SJ"
    sj_s "${SF[3]}"; e+=",\"host\":$SJ"; sj_s "${SF[4]}"; e+=",\"folder\":$SJ"
    if [ "${SF[5]}" = 1 ]; then e+=",\"folder_exists\":true"; else e+=",\"folder_exists\":false"; fi
    sj_s "${SF[6]}"; e+=",\"copied_log_path\":$SJ"
    if [ -n "${SF[6]}" ]; then e+=",\"row\":true"; else e+=",\"row\":false"; fi
    if [ "${SF[7]}" != 0 ]; then e+=",\"replication_running\":true}"; else e+=",\"replication_running\":false}"; fi
    o+="${o:+,}$e"
  done
  SJO+=",\"old_records\":[$o]"
  o=""
  sj_split ';' "${J[old_records_result]:-}"
  for u in "${SF[@]}"; do
    sj_split ':' "$u"; [ ${#SF[@]} -eq 4 ] && [ -n "${SF[0]}" ] || continue
    sj_s "${SF[0]}"; e="{\"node\":$SJ"; sj_s "${SF[1]}"; e+=",\"kind\":$SJ"; sj_s "${SF[2]}"; e+=",\"db\":$SJ"
    sj_i "${SF[3]}"; o+="${o:+,}$e,\"count\":$SJ}"
  done
  SJO+=",\"old_records_removed\":[$o]"
  for r in old_records_restored backup_left changed_files changed_kept self_started cancel_ignored fr_changed sa_utilities \
           stalled_takeover stalled_stopped_nodes stalled_unstopped nodes_not_seen port_blocked listener_left; do
    sj_kv "$r" "${J[$r]:-}"
  done
  if [ -n "${J[rollback_not_started]:-}" ]; then
    sj_kv rollback_not_started "${J[rollback_not_started]}"; sj_kv rollback_not_started_message "${J[rollback_not_started_message]:-}"
  fi
  if [ -n "${J[cleanup_not_started]:-}" ]; then
    sj_kv cleanup_not_started "${J[cleanup_not_started]}"; sj_kv cleanup_not_started_message "${J[cleanup_not_started_message]:-}"
  fi
  sj_kv not_removed "${J[not_removed]:-}"
  sj_kv rollback_result "${J[rollback_result]:-}"; sj_kv rollback_warnings "${J[rollback_warnings]:-}"; sj_kv run_warnings "${J[run_warnings]:-}"
  o=""
  if [ -f "$d/changes" ]; then
    while IFS= read -r line || [ -n "$line" ]; do
      sj_split $'\t' "$line"; [ ${#SF[@]} -ge 4 ] && [ -n "${SF[0]}" ] || continue
      sj_s "${SF[0]}"; e="{\"node\":$SJ"; sj_s "${SF[1]}"; e+=",\"stage\":$SJ"; sj_s "${SF[2]}"; e+=",\"step\":$SJ"
      sj_s "${SF[3]}"; e+=",\"kind\":$SJ"; sj_s "${SF[4]-}"; e+=",\"path\":$SJ"; sj_s "${SF[5]-}"; o+="${o:+,}$e,\"detail\":$SJ}"
    done < "$d/changes"
  fi
  SJO+=",\"changes\":[$o]"
  o=""
  if [ -f "$d/maybe_running" ]; then
    while IFS= read -r line || [ -n "$line" ]; do
      sj_split $'\t' "$line"; [ ${#SF[@]} -ge 2 ] && [ -n "${SF[0]}" ] || continue
      sj_s "${SF[0]}"; e="{\"node\":$SJ"; sj_s "${SF[1]}"; e+=",\"what\":$SJ"; sj_s "${SF[2]-}"; o+="${o:+,}$e,\"detail\":$SJ}"
    done < "$d/maybe_running"
  fi
  SJO+=",\"remote_maybe_running\":[$o]"
  # steps; step_no: the running step, else the first failed one; while it runs or after it was killed, between two
  # steps the next one (after the last one: the last one)
  if [ -f "$d/steps" ]; then
    while IFS= read -r line || [ -n "$line" ]; do
      sj_split $'\t' "$line"; [ ${#SF[@]} -ge 7 ] || continue
      n=$((n + 1))
      sj_i "${SF[0]}"; e="{\"no\":$SJ"; sj_s "${SF[1]}"; e+=",\"id\":$SJ"; sj_s "${SF[2]}"; e+=",\"title\":$SJ"
      sj_s "${SF[3]}"; e+=",\"node\":$SJ"; sj_s "${SF[4]}"; e+=",\"db\":$SJ"; sj_s "${SF[5]}"; e+=",\"state\":$SJ"
      sj_s "${SF[6]}"; e+=",\"detail\":$SJ"; sj_s "${SF[7]-}"; steps+="${steps:+,}$e,\"stage\":$SJ}"
      sid[n]=${SF[1]} snode[n]=${SF[3]} sdb[n]=${SF[4]}
      { [ "${SF[5]}" = running ] || { [ $cur = 0 ] && [ "${SF[5]}" = failed ]; }; } && cur=$n
      [ $fp = 0 ] && [ "${SF[5]}" = pending ] && fp=$n
    done < "$d/steps"
  fi
  if [ $cur = 0 ] && [ $n -gt 0 ] && { [ "$st" = running ] || [ "$st" = interrupted ]; }; then
    if [ $fp -gt 0 ]; then cur=$fp; else cur=$n; fi
  fi
  SJO+=",\"steps\":[$steps],\"step_count\":$n,\"step_no\":$cur"
  sj_kv step "${sid[cur]-}"; sj_kv step_node "${snode[cur]-}"; sj_kv step_db "${sdb[cur]-}"
  SJO+="}"
  { printf '%s\n' "$SJO" > "$d/status.json.tmp.$BASHPID" && mv -f "$d/status.json.tmp.$BASHPID" "$d/status.json"; } 2>/dev/null \
    || rm -f "$d/status.json.tmp.$BASHPID" 2>/dev/null
  return 0
}

# =========================================================================== watch mode
# Runs the job (this file, already open on fd 3, hashed by the manager) and, however it ends,
# closes the job's ssh connections (one ControlMaster per node) and removes their socket folder.
#   ha_task.sh --watch [--ssh-config <file> --cp-dir <folder>] -- <job arguments...>
# Both or neither: with no node to log in to (check_server, a rollback with every other node abandoned) the manager
# gives neither, and there is nothing to close.
# A cancel goes to the job's pid (job file), not to this shell. The watch is the job's parent.
if [ "${1:-}" = --watch ]; then
shift
{
# the manager runs the watch from fd 4 (the same hashed file as fd 3): not passed on
exec 4<&- 2>/dev/null

# mark_interrupted <script arguments>: the script ended without its last state (killed): the job file says so, with
# the error and what to do, instead of status=running
mark_interrupted() {
  local a prev="" jd="" f st step name at tail act
  for a in "$@"; do [ "$prev" = --job-dir ] && jd=$a; prev=$a; done
  f="$jd/job"
  [ -n "$jd" ] && [ -f "$f" ] || return 0
  st=$(sed -n 's/^status=//p' "$f" | head -1)
  [ "$st" = running ] || return 0
  # it had decided its end (ending) and let go of the lock, then died before writing it: that end
  st=$(sed -n 's/^ending=//p' "$f" | head -1)
  if [ -n "$st" ]; then
    awk -v now="$(date +%s)" -v st="$st" '
      /^(status|phase|detail)=/ { next }
      /^ended_at=/ { e = 1 }
      { print }
      END { print "status=" st; print "phase=done"; print "detail="; if (!e) print "ended_at=" now }' "$f" > "$f.tmp.watch" && mv -f "$f.tmp.watch" "$f"
    echo "ha_task.sh --watch: the script ended before writing its last state ($st): job marked $st" >> "$jd/log"
    return 0
  fi
  # where it stopped, as status shows it: a rollback from the job file (the undo in hand); a run or plan from the step
  # table: the running step (else the first failed one), else the next pending one, else after the last one
  if [ "$(sed -n 's/^phase=//p' "$f" | head -1)" = rollback ]; then
    step=$(sed -n 's/^step_no=//p' "$f" | head -1)
    name=$(sed -n 's/^step_name=//p' "$f" | head -1)
    at=${step:+step $step${name:+ ($name)}}
    at="during the rollback${at:+, $at}"
  else
    at=$( [ -s "$jd/steps" ] && awk -F'\t' '
      { s = $2; if ($4 != "") s = s " " $4; if ($5 != "") s = s " " $5; r = "step " $1 " (" s ")" }
      $6 == "running" { run = r } $6 == "failed" && fail == "" { fail = r } $6 == "pending" && pend == "" { pend = r }
      { last = r }
      END { if (run != "") print "during " run; else if (fail != "") print "during " fail
            else if (pend != "") print "before " pend; else if (last != "") print "after " last }' "$jd/steps")
    if [ -z "$at" ]; then   # a job file from before the step table was the record
      step=$(sed -n 's/^step_no=//p' "$f" | head -1)
      name=$(sed -n 's/^step_name=//p' "$f" | head -1)
      at=${step:+during step $step${name:+ ($name)}}
    fi
    at=${at:-before its first step}
  fi
  # a plan or a check changes nothing; a cleanup only removes the old database folders the job kept aside
  a=$(sed -n 's/^action=//p' "$f" | head -1)
  case $a in
    plan|check_server|check_node|check_options) tail="a $a changes nothing on the nodes" act="Run the $a again" ;;
    cleanup) tail="a cleanup only removes the old database folders the job kept aside, some may be gone already" act="Run the cleanup again: it removes the kept folders that are left" ;;
    *) tail="what it changed so far stays until it is rolled back"
       act="Roll the job back (action rollback): it undoes what was done, after checking that the command the job had in flight no longer runs on its node" ;;
  esac
  awk -v now="$(date +%s)" -v at="$at" -v tail="$tail" -v act="$act" '
    /^(status|phase|error|message|error_action|ended_at|detail)=/ { next }
    { print }
    END {
      print "status=interrupted"; print "phase=done"; print "error=interrupted"; print "ended_at=" now; print "detail="
      print "message=the job stopped without finishing (killed) " at "; " tail
      print "error_action=" act
    }' "$f" > "$f.tmp.watch" 2>/dev/null && mv -f "$f.tmp.watch" "$f" && {
    echo "ha_task.sh --watch: the script ended without its last state: job marked interrupted" >> "$jd/log"; return 0; }
  rm -f "$f.tmp.watch" 2>/dev/null
  echo "ha_task.sh --watch: the script ended without its last state, and the job file could not be marked (its folder cannot be written)" >> "$jd/log"
  return 0
}

main() {
  local cfg="" cp="" pid h a prev=""
  while [ $# -gt 0 ]; do
    case $1 in
      --ssh-config) cfg=$2; shift 2 ;;
      --cp-dir) cp=$2; shift 2 ;;
      --) shift; break ;;
      *) echo "ha_task.sh --watch: unknown argument $1" >&2; return 2 ;;
    esac
  done
  if [ -n "$cfg$cp" ]; then
    [ -f "$cfg" ] && [ -n "$cp" ] || { echo "ha_task.sh --watch: --ssh-config and --cp-dir go together (both or neither)" >&2; return 2; }
  fi
  # A handler that does nothing, not an ignored signal: a signal ignored here would stay ignored in the script,
  # and bash cannot trap a signal that was ignored when it started (the cancel would do nothing).
  trap ':' TERM INT HUP
  bash /dev/fd/3 "$@" &
  pid=$!
  # 5: the dba passwords' pipe of a run (read by the script only)
  exec 3<&- 5<&-
  # the handler makes wait return early: wait again until the script is gone
  while kill -0 "$pid" 2>/dev/null; do wait "$pid"; done
  mark_interrupted "$@"
  for a in "$@"; do [ "$prev" = --job-dir ] && status_json_write "$a"; prev=$a; done
  [ -n "$cfg" ] || return 0
  # the node blocks only (not patterns such as the common "Host *")
  for h in $(awk '$1 == "Host" { for (i = 2; i <= NF; i++) if ($i !~ /[*?!]/) print $i }' "$cfg"); do
    timeout 10 ssh -F "$cfg" -O exit "$h" </dev/null >/dev/null 2>&1
  done
  case $cp in */hs?*) rm -rf -- "$cp" ;; esac
  return 0
}
main "$@"
exit $?
}
fi

# =========================================================================== askpass mode
# SSH_ASKPASS for the manager's ssh logins (the manager sets HA_TASK_MODE=askpass for them): prints what the manager
# writes once into the FIFO named by HA_ASKPASS_FIFO. Fails when the variable is empty or nothing comes within 20 s.
# After --node and --watch: an explicit mode argument wins over a variable left in the environment.
if [ "${HA_TASK_MODE:-}" = askpass ]; then
  [ -n "${HA_ASKPASS_FIFO:-}" ] || exit 1
  [ -p "$HA_ASKPASS_FIFO" ] || exit 1
  exec timeout 20 cat -- "$HA_ASKPASS_FIFO"
fi

# =========================================================================== interactive mode
# ha_task.sh --interactive [job options]: the stages the manager runs, asked on this terminal. What the options do not
# give is asked (defaults in brackets); then check_server, check_node for each node, check_options, plan and run, each a
# job of its own started through --watch as the manager starts it, with a y/n before each stage and before the run.
# The OS password of each node is read once without echo and kept in this shell only (not exported); every login
# passes it to ssh as the manager does (askpass mode, a FIFO removed as soon as it was read), so the jobs never see it.
# The database passwords are read without echo and go on descriptor 5. Ctrl-C during a job cancels it (TERM to the
# job), then asks whether to undo what it changed (rollback). Run as the CUBRID account on the server the job runs from.
# Exit: 0 the run succeeded, or the answers stopped it before a change; 1 a stage failed or was refused, or the run did
# not succeed (and its undo, if asked, did not end rolled_back); 3 the run did not succeed and its undo ended
# rolled_back (no node was added); 2 a wrong call; 130 Ctrl-C while asking.
# --input-file=<file> (also --input-file <file>, alone or after --interactive): the answers read from a file of
# "key = value" lines before the first stage (never run as code). A key that is there answers its question, an empty
# value too; a key that is not there is asked. The file is checked as a whole before any login, and a problem ends the
# call with 2 (the messages name the line and the key, never a value). The questions of the checking stages 1 to 5
# whether to go on are not asked; the host keys, the agreements and whether to run are asked as without the file.
if case ${1:-} in --interactive|--input-file|--input-file=*) true ;; *) false ;; esac; then
[ "$1" != --interactive ] || shift
{
unset SSH_ASKPASS SSH_ASKPASS_REQUIRE HA_ASKPASS_FIFO HA_TASK_MODE
umask 077
IA_NS="" IA_SHA="" IA_ROOT="" IA_JD="" IA_WPID="" IA_FRESH="" IA_CFG="" IA_CP="" IA_LFAIL="" IA_IF="" IA_IFSET="" IA_MISS="" IA_NEWF="" IA_BACKOK="" IA_PREP="" IA_LATE=""
IA_ME=$(id -un)
IA_REST=() IA_DBS=() IA_NEW=() IA_EX=() IA_IP=() IA_OPT=() IA_CONF=() IA_ACC=() IA_DBA=() IA_ARGS=() IA_DLIST=()
declare -A IA_PW=() IA_FP=() IA_ADDR=() IA_PORT=() IA_USER=() IA_AUTH=() IA_SEEN=() IA_IPGIVEN=() IA_IN=() IA_INL=()

ia_say() { printf '%s\n' "$*"; }
ia_err() { printf 'ha_task.sh --interactive: %s\n' "$*" >&2; }
ia_hex() { od -An -tx1 -N"$1" /dev/urandom | tr -d ' \n'; }

# ---- the screen: colours only on a terminal, and not with NO_COLOR or TERM=dumb (the same lines without them)
IA_TTY=0 IA_TOTAL="" IA_NCHK=0 IA_SRVST="" IA_GROUP="" C_B="" C_R="" C_G="" C_Y="" C_C="" C_0=""
ia_colors() {
  [ -t 1 ] && IA_TTY=1
  [ "$IA_TTY" = 1 ] && [ -z "${NO_COLOR+x}" ] && [ "${TERM:-dumb}" != dumb ] || return 0
  C_B=$'\033[1m' C_R=$'\033[31m' C_G=$'\033[32m' C_Y=$'\033[33m' C_C=$'\033[36m' C_0=$'\033[0m'
}
ia_cols() {
  local c=${COLUMNS:-}
  [[ $c =~ ^[0-9]+$ ]] || c=$(stty size </dev/tty 2>/dev/null | awk '{ print $2 }')
  [[ $c =~ ^[0-9]+$ ]] && [ "$c" -ge 40 ] || c=80
  printf '%s\n' "$c"
}
ia_rule() { local c; c=$(ia_cols); [ "$c" -le 78 ] || c=78; printf '%s%s%s\n' "$C_C" "$(printf '%*s' "$c" '' | tr ' ' "$1")" "$C_0"; }
# ia_wrap <indent> <text> [<more indent of the lines after the first, default 2>]: the text in lines that fit the terminal
ia_wrap() {
  printf '%s\n' "$2" | awk -v ind="$1" -v hang="${3:-2}" -v w="$(( $(ia_cols) - 1 ))" '{
    pad = sprintf("%" ind "s", ""); line = pad; e = 1; n = split($0, a, " ")
    for (i = 1; i <= n; i++) {
      if (!e && length(line) + 1 + length(a[i]) > w) { print line; line = pad sprintf("%" hang "s", ""); e = 1 }
      line = line (e ? "" : " ") a[i]; e = 0
    }
    print line }'
}
ia_stages() {
  echo
  ia_say "${C_B}The stages${C_0}"
  ia_say "  1. Check this server."
  ia_say "  2. Existing nodes: log in to each node of the HA group and check it."
  ia_say "  3. New nodes: enter each new node, then log in to it and check it."
  ia_say "  4. Choose the options and check all nodes together."
  ia_say "  5. Make the plan: the checks again, and the list of steps."
  ia_say "  6. Run the plan. If the run does not succeed, you can undo its changes."
  ia_say "Stages 1 to 5 change nothing. Only stage 6 changes the nodes."
}
ia_banner() {   # ia_banner <stage> <title> <what the stage does>
  echo; ia_rule =
  ia_say "$C_B Stage $1 of 6: $2$C_0"
  ia_rule =
  ia_wrap 0 "$3" 0
}
# ia_doing <log line>: a node command in the job's log ("[hh:mm:ss] <host>: <command> <args>") in words, else nothing
ia_doing() {
  local h c w x=()
  [[ $1 =~ ^\[[0-9:]{8}\]\ ([A-Za-z0-9._-]+):\ ([a-z_]+)(\ (.*))?$ ]] || return 0
  h=${BASH_REMATCH[1]} c=${BASH_REMATCH[2]}
  read -r -a x <<< "${BASH_REMATCH[4]}"
  case $c in
    info) w="reading its CUBRID settings and state" ;;
    version) w="reading the CUBRID version" ;;
    mode) w="reading the HA mode of ${x[*]}" ;;
    sa_utils) w="looking for utilities that use ${x[*]} in stand-alone mode" ;;
    used_bytes) w="measuring the data size of ${x[*]}" ;;
    archive_info) w="reading the log archives of ${x[*]}" ;;
    free) w="checking the free space in ${x[0]}" ;;
    writable) w="checking that the folders can be written" ;;
    exists) w="checking whether files are there" ;;
    realpath) w="reading the real paths of folders" ;;
    resolve|getent_ips) w="looking up the addresses of the host names" ;;
    hosts_write) w="writing cubrid_hosts.conf" ;;
    port_listen) w="listening on a port for the port check" ;;
    port_listen_end) w="ending the port check" ;;
    port_probe) w="testing the ports to ${x[0]}" ;;
    old_copies) w="looking for old copies of the database" ;;
    apply_rows) w="reading the replication records of ${x[0]}" ;;
    sha_files|undo_sha) w="reading the checksums of files" ;;
    conf_edit) w="changing a configuration file" ;;
    dbtxt_put|dbtxt_add_hosts) w="changing databases.txt" ;;
    undo_file) w="putting back a file" ;;
    mkdir) w="creating a folder" ;;
    recv) w="receiving a file" ;;
    recv_size) w="checking a partly received file" ;;
    remove|clear|rmdir_empty) w="removing what the job created" ;;
    backup) w="backing up ${x[0]}" ;;
    restore) w="restoring ${x[0]}" ;;
    keep_old) w="moving the old database ${x[0]} aside" ;;
    move_back) w="moving the old database back" ;;
    first_copylog) w="making the first copy of the replication log of ${x[0]}" ;;
    server_start|server_ensure) w="starting the database server" ;;
    server_stop|server_stop_ensure) w="stopping the database server" ;;
    server_pids) w="reading the database server processes" ;;
    boot_progress) w="waiting for the database servers to start" ;;
    master_start) w="starting cub_master" ;;
    master_down) w="stopping cub_master" ;;
    ha_start|ha_start_bg) w="starting HA" ;;
    ha_start_result) w="waiting for HA to start" ;;
    ha_stop) w="stopping HA" ;;
    down) w="stopping HA, the databases and the services" ;;
    up_rest) w="starting the services that ran before" ;;
    hb_status) w="reading the HA status" ;;
    reload|reload_ensure) w="reloading the HA settings" ;;
    repl|repl_stop_ensure) w="controlling the replication processes" ;;
    repl_info|repl_scan) w="reading the replication state" ;;
    bg_run) w="starting a task in the background" ;;
    bg_result) w="waiting for a background task" ;;
    bg_kill) w="stopping a background task" ;;
    busy) w="checking for commands that still run" ;;
    *) return 0 ;;
  esac
  printf '%s: %s\n' "$h" "$w"
}
# ia_envdiff <message>: "<PATH or LD_LIBRARY_PATH> differs from this server (there: <a>; here: <b>)" as the folders
# only one side has; any other message as it is
ia_envdiff() {
  local re='^(PATH|LD_LIBRARY_PATH) differs from this server \(there: (.*); here: (.*)\)$' v x a=() b=() miss=() more=()
  [[ $1 =~ $re ]] || { printf '%s\n' "$1"; return 0; }
  v=${BASH_REMATCH[1]}
  IFS=: read -r -a a <<< "${BASH_REMATCH[2]}"
  IFS=: read -r -a b <<< "${BASH_REMATCH[3]}"
  for x in "${b[@]}"; do [ -n "$x" ] && [[ " ${a[*]} " != *" $x "* ]] && [[ " ${miss[*]} " != *" $x "* ]] && miss+=("$x"); done
  for x in "${a[@]}"; do [ -n "$x" ] && [[ " ${b[*]} " != *" $x "* ]] && [[ " ${more[*]} " != *" $x "* ]] && more+=("$x"); done
  if [ ${#miss[@]} -eq 0 ] && [ ${#more[@]} -eq 0 ]; then
    printf '%s\n' "$v has the same folders as on this server, in another order or with repeats."
  else
    x=""
    [ ${#miss[@]} -eq 0 ] || x="$v lacks $(printf '%s, ' "${miss[@]}" | sed 's/, $//'), which this server has."
    [ ${#more[@]} -eq 0 ] || x+="${x:+ }$v also has $(printf '%s, ' "${more[@]}" | sed 's/, $//'), which this server does not have."
    printf '%s\n' "$x"
  fi
}
# ia_notes <Errors|Warnings>: "<node>\037<message>" lines on stdin, grouped by node, each message once; a warning
# already shown in an earlier stage is only counted
ia_notes() {
  local kind=$1 col node msg last="" hs out=() old=0 rep=""
  local -A once=()
  [ "$kind" = Errors ] && col=$C_R || col=$C_Y
  hs=" $(ia_hosts | tr '\n' ' ')$(uname -n) "
  while IFS=$'\037' read -r node msg; do
    [ -n "$msg" ] && [ -z "${once[$msg]:-}" ] || continue
    once[$msg]=1
    if [ "$kind" = Warnings ]; then
      [ -z "${IA_SEEN[$msg]:-}" ] || { old=$((old + 1)); continue; }
      IA_SEEN[$msg]=1
    fi
    if [[ $msg =~ ^([A-Za-z0-9._-]+):\ (.*)$ ]] && [[ $hs == *" ${BASH_REMATCH[1]} "* ]]; then
      [ -n "$node" ] || node=${BASH_REMATCH[1]}
      [ "$node" != "${BASH_REMATCH[1]}" ] || msg=${BASH_REMATCH[2]}
    fi
    out+=("${node:-~}"$'\037'"$msg")   # "~": not about one node; sorts last
  done
  if [ "$old" = 1 ]; then rep="The warning shown in an earlier stage is not repeated."
  elif [ "$old" != 0 ]; then rep="The $old warnings shown in an earlier stage are not repeated."; fi
  if [ ${#out[@]} -eq 0 ]; then
    [ -z "$rep" ] || ia_say "  No new warnings. $rep"
    return 0
  fi
  echo
  ia_say "  $col$C_B$kind (${#out[@]})$C_0${rep:+. $rep}"
  while IFS=$'\037' read -r node msg; do
    if [ "$node" != "$last" ]; then
      if [ "$node" = "~" ]; then ia_say "    ${C_B}General$C_0"; else ia_say "    $C_B$node$C_0"; fi
      last=$node
    fi
    ia_wrap 6 "- $(ia_envdiff "$msg")"
  done < <(printf '%s\n' "${out[@]}" | sort -s -t $'\037' -k1,1)
}
# the passwords leave this shell's memory (the end, Ctrl-C, a stop)
ia_forget() { local k; for k in "${!IA_PW[@]}"; do IA_PW[$k]=""; done; for k in "${!IA_IN[@]}"; do IA_IN[$k]=""; done; IA_PW=(); IA_IN=(); IA_ACC=(); IA_DBA=(); }
ia_quit() {
  echo; [ -z "$IA_JD" ] || rm -f -- "$IA_JD"/pw.* 2>/dev/null; ia_logout; ia_forget
  # a new job's folder where no job started yet (Ctrl-C while logging in)
  case ${IA_FRESH:-} in "$IA_ROOT"/????????????????????????????????) [ -e "$IA_FRESH/job" ] || rm -rf -- "$IA_FRESH" ;; esac
  ia_say "Stopped by Ctrl-C. Nothing more was done."; exit 130
}

# ---- JSON of this file's own writers (check.json, plan, ssh_prepare): read, not judged
# ia_jv <key>: the raw value of the first "<key>": on stdin (string, number, array or object)
ia_jv() {
  awk -v k="\"$1\":" 'BEGIN { RS = "\001" }
    { i = index($0, k); if (!i) exit 1; s = substr($0, i + length(k)); sub(/^[ \t\n]+/, "", s); n = length(s); c = substr(s, 1, 1)
      if (c == "\"") { for (j = 2; j <= n; j++) { ch = substr(s, j, 1); if (ch == "\\") j++; else if (ch == "\"") break }
                       print substr(s, 1, j); exit }
      if (c == "[" || c == "{") { d = 0; q = 0
        for (j = 1; j <= n; j++) { ch = substr(s, j, 1)
          if (q) { if (ch == "\\") j++; else if (ch == "\"") q = 0; continue }
          if (ch == "\"") q = 1; else if (ch == "[" || ch == "{") d++; else if (ch == "]" || ch == "}") { if (--d == 0) break } }
        print substr(s, 1, j); exit }
      match(s, /^[^,}\] \t\n]*/); print substr(s, 1, RLENGTH) }'
}
# ia_items: the elements of the JSON array on stdin, one per line
ia_items() {
  awk 'BEGIN { RS = "\001" }
    { s = $0; sub(/^[ \t\n]*\[/, "", s); n = length(s); d = 0; q = 0; b = 1
      for (j = 1; j <= n; j++) { ch = substr(s, j, 1)
        if (q) { if (ch == "\\") j++; else if (ch == "\"") q = 0; continue }
        if (ch == "\"") q = 1
        else if (ch == "[" || ch == "{") d++
        else if ((ch == "]" || ch == "}") && d > 0) d--
        else if ((ch == "," || ch == "]") && d == 0) { e = substr(s, b, j - b); gsub(/^[ \t\n]+|[ \t\n]+$/, "", e); if (e != "") print e
                                           b = j + 1; if (ch == "]") exit } } }'
}
# ia_txt: a JSON string (with its quotes) on stdin as one line of text
ia_txt() { local s; IFS= read -r s; s=${s#\"}; s=${s%\"}; s=${s//\\\"/\"}; s=${s//\\n/ | }; s=${s//\\t/ }; printf '%s\n' "${s//\\\\/\\}"; }
# ia_get <json> <key>: a string or number field as text (nothing when it is not there)
ia_get() { local v; v=$(printf '%s' "$1" | ia_jv "$2") || return 0; case $v in \"*) printf '%s\n' "$v" | ia_txt ;; *) printf '%s\n' "$v" ;; esac; }
# ia_list <json> <key>: the strings of an array field, one per line
ia_list() { local e; printf '%s' "$1" | ia_jv "$2" | ia_items | while IFS= read -r e; do printf '%s\n' "$e" | ia_txt; done; }

# ---- questions (from the terminal even inside a loop that reads a file)
# ia_clean <var>: what a terminal adds to typed text (the paste marks, other control characters) taken out
ia_clean() { local ia_c=${!1}; ia_c=${ia_c//$'\e[200~'/}; ia_c=${ia_c//$'\e[201~'/}; printf -v "$1" '%s' "${ia_c//[[:cntrl:]]/}"; }
ia_ask() {   # ia_ask <var> <question> [default]
  local ia_a
  read -r -p "$2${3:+ [$3]} " ia_a </dev/tty || ia_quit
  ia_clean ia_a
  printf -v "$1" '%s' "${ia_a:-${3:-}}"
}
# ia_flush: drop what was typed ahead, so it does not answer the next question
ia_flush() { local ia_j; while IFS= read -r -s -n 1 -t 0.05 ia_j </dev/tty; do :; done; }
ia_yn() {   # ia_yn <question> <y|n> [k]: 0 for yes; k: typed-ahead input dropped first, the answer shown after
  local ia_a
  [ "${3:-}" != k ] || ia_flush
  while :; do
    read -r -p "$1 [$([ "$2" = y ] && echo Y/n || echo y/N)] " ia_a </dev/tty || ia_quit
    ia_clean ia_a
    [ "$ia_a" != "<" ] || [ -z "$IA_BACKOK" ] || return 3   # among the questions asked together: the one before
    case ${ia_a:-$2} in
      y|Y|yes) [ "${3:-}" != k ] || ia_say "  Your answer: yes"; return 0 ;;
      n|N|no) [ "${3:-}" != k ] || ia_say "  Your answer: no"; return 1 ;;
    esac
    ia_say "  The answer \"$ia_a\" is not valid. Enter y or n."
  done
}
ia_secret() {   # ia_secret <var> <question>: without echo
  local ia_a
  ia_flush
  IFS= read -r -s -p "$2 " ia_a </dev/tty || ia_quit
  echo
  printf -v "$1" '%s' "$ia_a"
  ia_a=""
}
ia_go() { [ -z "$IA_IFSET" ] || return 0; ia_yn "  Do you want to continue?" y || { ia_logout; ia_forget; ia_say "Stopped. Nothing was changed."; exit 0; }; }

# ---- the node logins
# ia_logout: the ControlMasters of a login whose job did not start (a job's watch closes its own)
ia_logout() {
  local h
  [ -n "$IA_CFG" ] && [ -f "$IA_CFG" ] && for h in $(awk '$1 == "Host" { for (i = 2; i <= NF; i++) if ($i !~ /[*?!]/) print $i }' "$IA_CFG"); do
    timeout 10 ssh -F "$IA_CFG" -O exit "$h" </dev/null >/dev/null 2>&1
  done
  case $IA_CP in "$CUBRID"/tmp/hs?*) rm -rf -- "$IA_CP" ;; esac
  IA_CFG="" IA_CP=""
}
# ia_master <host> <log>: one login, the password given once to ssh's askpass (this file in askpass mode) through a FIFO.
# The writer is a subshell of this shell (printf is a builtin: no argument list or environment holds the password);
# the FIFO goes as soon as it was read, so a second question gets no answer.
ia_master() {
  local h=$1 log=$2 fifo pid wpid end rc kind=KbdInteractiveAuthentication
  [ "${IA_AUTH[$h]}" = password ] && kind=PasswordAuthentication
  fifo=$IA_JD/pw.$(ia_hex 4)
  mkfifo -m 600 "$fifo" || return 1
  SSH_ASKPASS=$IA_NS SSH_ASKPASS_REQUIRE=force DISPLAY=x HA_TASK_MODE=askpass HA_ASKPASS_FIFO=$fifo \
    setsid ssh -F "$IA_CFG" -M -N -f -o ControlMaster=yes -o ControlPersist=yes -o BatchMode=no \
    -o "PreferredAuthentications=${IA_AUTH[$h]}" -o NumberOfPasswordPrompts=1 -o "$kind=yes" "$h" </dev/null >"$log" 2>&1 &
  pid=$!
  { printf '%s\n' "${IA_PW[$h]}" > "$fifo"; } 2>/dev/null &
  wpid=$!
  end=$(( $(date +%s) + 30 ))
  while kill -0 "$pid" 2>/dev/null && kill -0 "$wpid" 2>/dev/null && [ "$(date +%s)" -lt "$end" ]; do sleep 0.1; done
  rm -f -- "$fifo"
  kill "$wpid" 2>/dev/null; wait "$wpid" 2>/dev/null
  while kill -0 "$pid" 2>/dev/null && [ "$(date +%s)" -lt "$end" ]; do sleep 0.1; done
  kill -0 "$pid" 2>/dev/null && { kill -KILL "$pid" 2>/dev/null; echo "the node did not answer in time (step: login)" >> "$log"; }
  wait "$pid"; rc=$?
  [ $rc -eq 0 ] && timeout 10 ssh -F "$IA_CFG" -O check "$h" </dev/null >/dev/null 2>&1
}
# ia_login <job dir> <host...>: the host keys first (ssh_prepare, confirmed here once), then a login per node
ia_login() {
  local jd=$1 run out rc it h code a need bad i log lines
  shift
  IA_LFAIL=""
  run=$(ia_hex 4)
  IA_CP=$CUBRID/tmp/hs$(ia_hex 4)
  mkdir -m 700 "$IA_CP" || { ia_say "  The folder $IA_CP could not be created. Check the free space and the permissions of \$CUBRID/tmp."; IA_CP=""; IA_LFAIL=local; return 1; }
  ia_say "  Reading the SSH host keys of $*."
  while :; do
    lines=""
    for h in "$@"; do lines+="$h"$'\t'"${IA_ADDR[$h]:-$h}"$'\t'"${IA_PORT[$h]}"$'\t'"${IA_USER[$h]}"$'\t'"${IA_FP[$h]:-}"$'\n'; done
    out=$(printf '%s' "$lines" | bash /dev/fd/3 --ssh-prepare --job-dir "$jd" --run "$run" --control-dir "$IA_CP" 3<"$IA_NS"); rc=$?
    if [ $rc -eq 2 ]; then ia_say "  $(ia_get "$out" message)"; IA_LFAIL=$(ia_get "$out" code); IA_LFAIL=${IA_LFAIL:-ssh_failed}; ia_logout; return 1; fi
    need=0 bad=0
    while IFS= read -r it; do
      h=$(ia_get "$it" host) code=$(ia_get "$it" code)
      case $code in
        ok) IA_AUTH[$h]=$(ia_get "$it" auth) ;;
        hostkey_unknown)
          ia_say "  The SSH host key fingerprint of $h is $(ia_get "$it" hostkey_sha256) ($(ia_get "$it" hostkey_type))."
          if ia_yn "  Does this fingerprint match the host key of $h?" n k; then IA_FP[$h]=$(ia_get "$it" hostkey_sha256); need=1; else bad=1 IA_LFAIL+=" hostkey"; fi ;;
        *) ia_say "  $(ia_get "$it" message)"; a=$(ia_get "$it" action); [ -z "$a" ] || ia_say "  What to do: $a"; bad=1 IA_LFAIL+=" $code"
           [ "$code" != hostkey_mismatch ] || unset "IA_FP[$h]" ;;   # the key changed: confirmed again at the next login
      esac
    done < <(printf '%s' "$out" | ia_jv nodes | ia_items)
    [ $bad = 0 ] || { ia_logout; return 1; }
    [ $need = 1 ] || break
  done
  IA_CFG=$jd/ssh_config.$run
  i=0
  for h in "$@"; do
    log=$jd/login.$run.$i.log
    while :; do
      if [ -z "${IA_PW[$h]+x}" ]; then ia_secret "IA_PW[$h]" "  What is the OS password of ${IA_USER[$h]} on $h? (The input is not shown.)"; fi
      ia_master "$h" "$log" && { ia_say "  $C_G[ ok ]$C_0 Logged in to $h as ${IA_USER[$h]}."; break; }
      if grep -q -e "Permission denied" -e "Too many authentication failures" "$log" 2>/dev/null; then
        ia_say "  $h refused the login of ${IA_USER[$h]}. The password may be wrong, or the account may not be allowed to log in."
        unset "IA_PW[$h]"
        ia_yn "  Do you want to enter the password of ${IA_USER[$h]} on $h again?" y && continue
        IA_LFAIL=auth
      else
        out=$(bash /dev/fd/3 --ssh-classify --host "$h" --port "${IA_PORT[$h]}" < "$log" 3<"$IA_NS")
        ia_say "  $(ia_get "$out" message)"; a=$(ia_get "$out" action); [ -z "$a" ] || ia_say "  What to do: $a"
        IA_LFAIL=$(ia_get "$out" code)
        [ "$IA_LFAIL" != hostkey_mismatch ] || unset "IA_FP[$h]"
      fi
      ia_logout; return 1
    done
    i=$((i + 1))
  done
}

# ---- one job
# ia_fd5 <flag>: the records of descriptor 5 (printf is a builtin: the passwords are in no argument list)
ia_fd5() {
  local i
  case $1 in
    --db-accounts-fd5) for (( i = 0; i < ${#IA_ACC[@]}; i += 3 )); do printf 'account\0%s\0%s\0%s\0' "${IA_ACC[@]:i:3}"; done ;;
    --dba-passwords-fd5) for (( i = 0; i < ${#IA_DBA[@]}; i += 2 )); do printf 'dba\0%s\0%s\0' "${IA_DBA[@]:i:2}"; done ;;
  esac
}
# Ctrl-C while a job runs: TERM to the job (it decides when the cancel takes effect), as the manager's cancel
ia_on_int() {
  local p st
  p=$(sed -n 's/^pid=//p' "$IA_JD/job" 2>/dev/null | head -n 1)
  st=$(sed -n 's/^status=//p' "$IA_JD/job" 2>/dev/null | head -n 1)
  if [ -n "$p" ] && [ "$st" = running ]; then kill -TERM "$p" 2>/dev/null; else pkill -TERM -P "$IA_WPID" 2>/dev/null; fi
  [ "$IA_TTY" != 1 ] || printf '\r\033[K'
  echo; ia_say "  A cancel request was sent. Please wait until the job stops."
}
# ia_progress: the steps as they start, fail or are undone, until the watch ends
# ia_progress <job dir> <action>: each step as it starts and as it ends (or fails, or is undone), and on a terminal a
# line under it that shows what the job does now (the newest node command of its log) and for how long. A rollback
# shows only what it undoes. The total ("of N") only for run and rollback: the plan said it; a check stage's step
# list grows while it runs.
ia_progress() {
  local jd=$1 act=$2 spin='|/-\' k=0 n tot no id title node db state detail cur="" curt=0 doing="" ln
  curt=$SECONDS
  local lpos=0 size new w txt tag dur last=0 where el
  local -A done0=() shown=()
  w=$(ia_cols)
  case $act in run|rollback) tot=$IA_TOTAL ;; *) tot="" ;; esac
  if [ "$act" = rollback ]; then
    [ -f "$jd/steps" ] && while IFS=$'\037' read -r no id title node db state detail _; do done0[$no]=$state; done < <(tr '\t' '\037' < "$jd/steps")
    lpos=$(wc -c < "$jd/log" 2>/dev/null || echo 0)
  fi
  while :; do
    kill -0 "$IA_WPID" 2>/dev/null || last=1
    if [ -f "$jd/log" ]; then
      size=$(wc -c < "$jd/log")
      if [ "$size" -gt "$lpos" ]; then
        new=$(tail -c +$((lpos + 1)) "$jd/log" | head -c $((size - lpos)))
        lpos=$size
        while IFS= read -r ln; do
          txt=$(ia_doing "$ln")
          [ -n "$txt" ] && [ "$txt" != "$doing" ] || continue
          doing=$txt
          [ "$IA_TTY" = 1 ] || ia_say "      $doing"
        done <<< "$new"
      fi
    fi
    if [ -f "$jd/steps" ]; then
      n=$(wc -l < "$jd/steps")
      [ -z "$tot" ] || [ "$n" -le "$tot" ] || tot=$n
      while IFS=$'\037' read -r no id title node db state detail _; do
        where=$node; [ -z "$db" ] || where+="${where:+, }$db"
        txt="  Step $no${tot:+ of $tot}: $title${where:+ ($where)}"
        case $state in
          running)
            [ "$act" != rollback ] && [ "$cur" != "$no" ] || continue
            [ "$IA_TTY" != 1 ] || printf '\r\033[K'
            ia_say "$txt"
            cur=$no curt=$SECONDS ;;
          done|failed|rolled_back|rollback_failed|rollback_not_tried|abandoned)
            [ -z "${shown[$no:$state]:-}" ] || continue
            shown[$no:$state]=1
            [ "${done0[$no]:-}" != "$state" ] || continue
            [ "$act" != rollback ] || [ "$state" != done ] || continue
            [ "$IA_TTY" != 1 ] || printf '\r\033[K'
            dur=""
            if [ "$cur" = "$no" ]; then dur=" $((SECONDS - curt)) s"; cur=""; else ia_say "$txt"; fi
            curt=$SECONDS doing=""   # until the next step starts, the live line counts from here and names no old work
            case $state in
              done) tag="$C_G[ ok ]$C_0$dur" ;;
              failed) tag="$C_R[FAILED]$C_0${dur:+ after$dur}" ;;
              rolled_back) tag="$C_G[undone]$C_0" ;;
              rollback_failed) tag="$C_R[UNDO FAILED]$C_0" ;;
              rollback_not_tried) tag="$C_Y[not undone]$C_0" ;;
              abandoned) tag="$C_Y[left as it is]$C_0" ;;
            esac
            ia_say "    $tag"
            # the job marks a step undone after each of its undo lines: a later line of it may still fail
            case $state in rollback_failed|rollback_not_tried) [ -z "${shown[$no:rolled_back]:-}" ] || ia_say "      Only part of this step was undone." ;; esac
            [ -z "$detail" ] || [ "$state" = done ] || [ "$state" = rolled_back ] || ia_wrap 6 "$detail" ;;
        esac
      done < <(tr '\t' '\037' < "$jd/steps")
    fi
    [ "$last" = 0 ] || break
    if [ "$IA_TTY" = 1 ]; then
      k=$(( (k + 1) % 4 ))
      el=$((SECONDS - curt))
      txt="    [${spin:k:1}] $((el / 60)):$(printf '%02d' $((el % 60)))${doing:+  $doing}"
      [ ${#txt} -lt "$w" ] || txt="${txt:0:$((w - 4))}..."
      printf '\r\033[K%s' "$txt"
    fi
    sleep 0.5
  done
  [ "$IA_TTY" != 1 ] || printf '\r\033[K'
}
# ia_job <action> <job dir> <host to log in to...>: the job through --watch with IA_ARGS; prints its end
ia_job() {
  local act=$1 jd=$2 w=() a=() f5=()
  shift 2
  IA_JD=$jd IA_CFG="" IA_CP=""
  [ "$act" = rollback ] || IA_FRESH=$jd   # a Ctrl-C before the job starts removes this new folder
  if [ $# -gt 0 ]; then
    # a login that failed: a new job's folder goes (nothing ran in it), as the manager does
    ia_login "$jd" "$@" || { [ "$act" = rollback ] || case $jd in "$IA_ROOT"/????????????????????????????????) rm -rf -- "$jd" ;; esac; return 1; }
    w=(--ssh-config "$IA_CFG" --cp-dir "$IA_CP") a=(--ssh-config "$IA_CFG")
  fi
  case $act in
    check_server|plan) [ ${#IA_ACC[@]} -eq 0 ] || f5=(--db-accounts-fd5) ;;
    run) [ ${#IA_DBA[@]} -eq 0 ] || f5=(--dba-passwords-fd5) ;;
  esac
  trap ia_on_int INT
  setsid bash /dev/fd/4 --watch "${w[@]}" -- "$act" --job-dir "$jd" "${a[@]}" --node-script-sha256 "$IA_SHA" "${f5[@]}" \
    "${IA_ARGS[@]}" 3<"$IA_NS" 4<"$IA_NS" 5< <(ia_fd5 "${f5[0]:-}") </dev/null >/dev/null 2>&1 &
  IA_WPID=$! IA_FRESH=""
  IA_CFG="" IA_CP=""   # the watch logs out and removes the folder
  ia_progress "$jd" "$act"
  while kill -0 "$IA_WPID" 2>/dev/null; do wait "$IA_WPID" 2>/dev/null; done
  trap ia_quit INT
  ia_end "$jd" "$act"
}
ia_jobval() { sed -n "s/^$2=//p" "$1/job" 2>/dev/null | head -n 1; }
# ia_undo_left <job dir>: the run left changes to undo, by the job's own test (undo_pending, group_down): the HA
# group stopped, or a change in its undo log that is not undone
ia_undo_left() {
  [ "$(ia_jobval "$1" group_down)" = yes ] && return 0
  [ "$(ia_jobval "$1" undone)" != yes ] && [ -s "$1/undo" ] &&
    awk -F'\t' '$1 == "U" { u[$2] = 1; n++ } $1 == "D" && ($2 in u) { delete u[$2]; n-- } END { exit !(n > 0) }' "$1/undo"
}
ia_end() {   # ia_end <job dir> [action]: the job's end as its job file says it
  local jd=$1 st m e left=""
  st=$(ia_jobval "$jd" status) m=$(ia_jobval "$jd" message) e=$(ia_jobval "$jd" error_action)
  # the undo is asked next (ia_main): what is left on the nodes, instead of the job's advice to roll back; an undo
  # that failed keeps the job's advice too (the node and the command)
  case ${2:-}:$st in
    run:fail|run:cancelled|run:interrupted) ! ia_undo_left "$jd" || { left="The changes made by the steps that finished are still on the nodes."; e=""; } ;;
    run:rollback_failed|rollback:rollback_failed) left="Some changes could not be undone and are still on the nodes." ;;
  esac
  case $st in
    success) ia_say "  $C_G${C_B}Result: finished successfully.$C_0" ;;
    rolled_back) ia_say "  $C_Y${C_B}Result: the changes were undone.$C_0" ;;
    cancelled) ia_say "  $C_Y${C_B}Result: cancelled.$C_0" ;;
    interrupted) ia_say "  $C_R${C_B}Result: interrupted.$C_0" ;;
    fail) ia_say "  $C_R${C_B}Result: failed.$C_0" ;;
    rollback_failed) ia_say "  $C_R${C_B}Result: the undo failed.$C_0" ;;
    *) ia_say "  $C_R${C_B}Result: the job ended with the status ${st:-unknown}.$C_0" ;;
  esac
  [ -z "$m" ] || [ "$st" = success ] || ia_wrap 2 "Reason: $m"
  [ -z "$left" ] || ia_wrap 2 "$left"
  [ -z "$e" ] || [ "$st" = success ] || ia_wrap 2 "What to do: $e"
  [ "$st" = success ]
}
# ia_check_show <job dir>: the errors and the new warnings of a check stage
ia_check_show() {
  local c=$1/check.json j it
  [ -f "$c" ] || return 0
  j=$(cat "$c")
  ia_notes Errors < <(printf '%s' "$j" | ia_jv errors | ia_items | while IFS= read -r it; do printf '%s\037%s\n' "$(ia_get "$it" node)" "$(ia_get "$it" message)"; done)
  ia_notes Warnings < <(printf '%s' "$j" | ia_jv warnings | ia_items | while IFS= read -r it; do printf '%s\037%s\n' "$(ia_get "$it" node)" "$(ia_get "$it" message)"; done)
}
ia_newjob() {   # a job folder of its own for each stage, as the manager makes it
  local d
  d=$IA_ROOT/$(ia_hex 16)
  mkdir -m 700 "$d" || { ia_err "The job folder $d could not be created. Check the free space and the permissions of \$CUBRID/tmp."; return 1; }
  printf '%s' "$d"
}
ia_hosts() {   # every node of the request, the existing ones first
  local s
  for s in "${IA_EX[@]}"; do printf '%s\n' "${s%%:*}"; done
  for s in "${IA_NEW[@]}"; do s=${s#*:}; printf '%s\n' "${s%%:*}"; done
}
ia_ip_args() {   # --node-ip of the given hosts (only those with an address)
  local h
  for h in "$@"; do [ -z "${IA_ADDR[$h]:-}" ] || printf '%s\n' --node-ip "$h=${IA_ADDR[$h]}"; done
}
ia_node_from() {   # ia_node_from <host> <port> <user> [address]
  IA_PORT[$1]=$2 IA_USER[$1]=$3
  [ -z "${4:-}" ] || IA_ADDR[$1]=$4
}
ia_given() { [[ " ${IA_REST[*]} " == *" $1 "* ]]; }

# ---- the form of an answer, as the job checks its arguments; a wrong one is asked again
ia_name() { [[ $1 =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,254}$ ]]; }
ia_port() { [[ $1 =~ ^[0-9]{1,5}$ ]] && [ "$((10#$1))" -ge 1 ] && [ "$((10#$1))" -le 65535 ]; }
ia_addr_ok() { [ -z "$1" ] || { [[ $1 =~ ^([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})$ ]] && [ "${BASH_REMATCH[1]}" -le 255 ] && [ "${BASH_REMATCH[2]}" -le 255 ] && [ "${BASH_REMATCH[3]}" -le 255 ] && [ "${BASH_REMATCH[4]}" -le 255 ]; }; }
ia_path_ok() { [ -z "$1" ] || [[ $1 =~ ^/[A-Za-z0-9._/-]*$ && $1 != *..* && ${#1} -gt 1 ]]; }
ia_limit_ok() { [[ $1 =~ ^[0-9]{1,5}$ ]]; }
ia_nameres_ok() { [ "$1" = auto ] || [ "$1" = cubrid_hosts ]; }
ia_user_ok() { [ -z "$1" ] || ia_name "$1"; }
ia_role_ok() { [ "$1" = slave ] || [ "$1" = replica ]; }
ia_role_end_ok() { [ -z "$1" ] || ia_role_ok "$1"; }
ia_dbs_ok() { local d a=(); read -r -a a <<< "$1"; [ ${#a[@]} -gt 0 ] || return 1; for d in "${a[@]}"; do ia_name "$d" || return 1; done; }
# "<" goes back to the question before among the questions asked together (IA_BACKOK set by their caller: ia_askv and
# ia_askc return 3, ia_yn too); the first of them, or a question asked alone, says so and asks again. Not for passwords
# (one may be "<").
ia_noback() { ia_say "  This is the first question here, so there is no question before it to go back to."; }
# ia_askv <var> <question> <default> <check> <what to enter>: a wrong answer is asked again
ia_askv() {
  local ia_v
  while :; do
    ia_ask ia_v "$2" "$3"
    if [ "$ia_v" = "<" ]; then [ -z "$IA_BACKOK" ] || return 3; ia_noback; continue; fi
    "$4" "$ia_v" && break
    if [ -n "$ia_v" ]; then ia_say "  The answer \"$ia_v\" is not valid. Enter $5."
    else ia_say "  An empty answer is not valid here. Enter $5."; fi
  done
  printf -v "$1" '%s' "$ia_v"
}
# ia_askc <var> <question> <hint without an earlier value> <what an empty value does> <earlier value> <check> <what to
# enter>: an answer that may be empty; the earlier value is the default (Enter keeps it) and - clears it
ia_askc() {
  local ia_v
  while :; do
    if [ -n "$5" ]; then ia_ask ia_v "$2 Enter - to clear it and $4." "$5"
    else ia_ask ia_v "$2 $3" ""; fi
    if [ "$ia_v" = "<" ]; then [ -z "$IA_BACKOK" ] || return 3; ia_noback; continue; fi
    [ "$ia_v" != - ] || ia_v=""
    "$6" "$ia_v" && break
    if [ -n "$5" ]; then ia_say "  The answer \"$ia_v\" is not valid. Enter $7, or enter - to clear it."
    else ia_say "  The answer \"$ia_v\" is not valid. Enter $7, or press Enter to leave it empty."; fi
  done
  printf -v "$1" '%s' "$ia_v"
}

# ia_ask_pk <db> [earlier user]: the database user and password for the primary key check of <db> (none when empty)
ia_ask_pk() {
  local u p
  if [ -z "${2+x}" ] && ia_in "pk_user.$1"; then u=${IA_IN[pk_user.$1]}
  else ia_askc u "  Which database user should be used to check the tables of $1?" "Press Enter to skip this check." "skip this check" "${2:-}" ia_user_ok "a user name"; fi
  [ -n "$u" ] || return 0
  if [ -z "${2+x}" ] && ia_in "pk_password.$1"; then p=${IA_IN[pk_password.$1]}
  else ia_secret p "  What is the password of the database user $u in $1? (The input is not shown.)"; fi
  IA_ACC+=("$1" "$u" "$p"); p=""
}
ia_acc_user() { local i; for (( i = 0; i < ${#IA_ACC[@]}; i += 3 )); do [ "${IA_ACC[i]}" != "$1" ] || printf '%s\n' "${IA_ACC[i + 1]}"; done; }
ia_acc_drop() { local i a=(); for (( i = 0; i < ${#IA_ACC[@]}; i += 3 )); do [ "${IA_ACC[i]}" = "$1" ] || a+=("${IA_ACC[@]:i:3}"); done; IA_ACC=("${a[@]}"); }

# ---- the values of a node: asked once, then (those that failed) when its check fails
# ia_ask_node <ex|new> <index> <fields> [again]: fields out of role (role0: of the first new node, role1: of the next,
# with no default, so that Enter always means there is none: 1) host port user addr, the earlier values as the defaults; "<" goes back to the field
# before. A changed host, port or address confirms the host key again; a changed host or user asks the password again.
# An address given with --node-ip is taken the first time and asked (as the default) when the node is asked again.
ia_ask_node() {
  local k=$1 i=$2 fl=() j=0 rc r="" h p u a h0 p0 u0 a0 x hp
  read -r -a fl <<< "$3"
  if [ "$k" = ex ]; then IFS=: read -r h p u <<< "${IA_EX[$i]}"; x=12
  else IFS=: read -r r h p u <<< "${IA_NEW[$i]}"; x=13; fi
  h0=$h p0=$p u0=$u a0=""
  [ -z "$h" ] || a0=${IA_ADDR[$h]:-}
  a=$a0
  IA_BACKOK=1
  while [ $j -lt ${#fl[@]} ]; do
    rc=0
    case ${fl[j]} in
      role) ia_askv r "  What is the role of the new node $h? Enter slave or replica." "$r" ia_role_ok "slave or replica"; rc=$? ;;
      role0) ia_askv r "  What is the role of the first new node? Enter slave or replica." "$r" ia_role_ok "slave or replica"; rc=$? ;;
      role1) ia_askv r "  What is the role of the next new node? Enter slave or replica, or press Enter if there are no more nodes." "" ia_role_end_ok "slave or replica, or press Enter if there are no more nodes"; rc=$?
             [ $rc -ne 0 ] || [ -n "$r" ] || { IA_BACKOK=""; return 1; } ;;
      host) hp=$h
            ia_askv h "  What is the host name of the new $r?" "$h" ia_name "a host name made of letters, digits, '.', '_' or '-', for example node2"; rc=$?
            # another host: the address of the earlier one is not its default
            [ "$h" = "$hp" ] || { if [ "$h" = "$h0" ]; then a=$a0; else a=""; fi; } ;;
      port) ia_askv p "  What is the SSH port of $h?" "${p:-22}" ia_port "a port number from 1 to 65535, for example 22"; rc=$? ;;
      user) ia_askv u "  Which OS user should be used to log in to $h over SSH?" "${u:-$IA_ME}" ia_name "a user name made of letters, digits, '.', '_' or '-', for example $IA_ME"; rc=$? ;;
      addr)
        if [ -n "${IA_IPGIVEN[$h]:-}" ] && [ -z "${4:-}" ]; then
          a=${IA_ADDR[$h]}
          ia_say "  The IP address of $h is $a, as given with --node-ip."
        else
          ia_askc a "  What is the IP address of $h?" "Press Enter without an address to connect by host name." "connect by host name" "$a" ia_addr_ok "an IPv4 address such as 192.0.2.$x"; rc=$?
        fi ;;
    esac
    if [ $rc -eq 3 ]; then
      if [ $j -eq 0 ]; then ia_noback; else j=$((j - 1)); fi
      continue
    fi
    j=$((j + 1))
  done
  IA_BACKOK=""
  [[ " $3 " != *" addr "* ]] || unset "IA_IPGIVEN[$h]"
  if [ "$h" != "$h0" ]; then
    [ -z "$h0" ] || unset "IA_ADDR[$h0]" "IA_FP[$h0]" "IA_PW[$h0]" "IA_AUTH[$h0]" "IA_PORT[$h0]" "IA_USER[$h0]" "IA_IPGIVEN[$h0]"
    unset "IA_FP[$h]" "IA_PW[$h]" "IA_AUTH[$h]"
  else
    [ "$p" = "$p0" ] && [ "$a" = "$a0" ] || unset "IA_FP[$h]" "IA_AUTH[$h]"
    [ -z "$u0" ] || [ "$u" = "$u0" ] || unset "IA_PW[$h]" "IA_AUTH[$h]"
  fi
  if [ -n "$a" ]; then IA_ADDR[$h]=$a; else unset "IA_ADDR[$h]"; fi
  ia_node_from "$h" "$p" "$u"
  if [ "$k" = ex ]; then IA_EX[$i]="$h:$p:$u"; else IA_NEW[$i]="$r:$h:$p:$u"; fi
}
# ---- the values before a check: a number asks that value again (the same rules as above), Enter goes on, n stops
ia_fname() { case $1 in role) echo Role ;; host) echo "Host name" ;; port) echo "SSH port" ;; user) echo "OS user" ;; addr) echo "IP address" ;; pw) echo "OS password" ;; esac; }
ia_fval() {   # ia_fval <field> <host> [role port user]: a value as the summaries show it (a password only whether it is in)
  case $1 in
    role) printf '%s' "${3:-}" ;; host) printf '%s' "$2" ;; port) printf '%s' "${4:-}" ;; user) printf '%s' "${5:-}" ;;
    addr) printf '%s' "${IA_ADDR[$2]:-none (by host name)}" ;;
    pw) if [ -n "${IA_PW[$2]+x}" ]; then printf 'entered'; else printf 'not entered (asked at the login)'; fi ;;
  esac
}
# ia_change <ex|new> <index> <field>: one value of a node asked again (the password without echo, the address with
# the host)
ia_change() {
  local h u d
  if [ "$1" = ex ]; then IFS=: read -r h d u <<< "${IA_EX[$2]}"; else IFS=: read -r d h d u <<< "${IA_NEW[$2]}"; fi
  case $3 in
    pw) ia_secret "IA_PW[$h]" "  What is the OS password of $u on $h? (The input is not shown.)" ;;
    host) ia_ask_node "$1" "$2" "host addr" again ;;   # another host: its address is asked too
    *) ia_ask_node "$1" "$2" "$3" again ;;
  esac
}
# ia_review_node <ex|new> <index>: the values of one node before its check
ia_review_node() {
  local k=$1 i=$2 fl r h p u v n f
  if [ "$k" = ex ]; then fl=(port user addr pw); else fl=(role host port user addr pw); fi
  while :; do
    if [ "$k" = ex ]; then IFS=: read -r h p u <<< "${IA_EX[$i]}"; r=""; else IFS=: read -r r h p u <<< "${IA_NEW[$i]}"; fi
    ia_say "  The values for $h:"
    n=0
    for f in "${fl[@]}"; do n=$((n + 1)); printf '    %d. %-12s %s\n' "$n" "$(ia_fname "$f")" "$(ia_fval "$f" "$h" "$r" "$p" "$u")"; done
    ia_ask v "  Enter a number to change that value, press Enter to check $h, or enter n to stop." ""
    case $v in
      "") return 0 ;;
      n|N) ia_logout; ia_forget; ia_say "Stopped. Nothing was changed."; exit 0 ;;
    esac
    if [[ $v =~ ^[0-9]+$ ]] && [ "$((10#$v))" -ge 1 ] && [ "$((10#$v))" -le $n ]; then ia_change "$k" "$i" "${fl[$((10#$v - 1))]}"
    else ia_say "  The answer \"$v\" is not valid. Enter a number from 1 to $n, press Enter, or enter n."; fi
  done
}
# ia_review_all <check | file>: every node and option, numbered (check: before the check of all nodes, a changed node
# is checked again at once; file: the values of an input file and the answers, before any check)
ia_review_all() {
  local m=$1 i h p u r v n rc sel=() rows=() w c j line k f o lab val opt
  while :; do
    sel=() rows=("|Node|Role|SSH port|OS user|IP address|OS password") n=0
    [ ${#IA_EX[@]} -eq 0 ] || rows+=("Existing nodes")
    for i in "${!IA_EX[@]}"; do
      IFS=: read -r h p u <<< "${IA_EX[$i]}"
      rows+=("|$h|${IA_EXROLE[$i]:-existing}|$((n + 1))) $p|$((n + 2))) $u|$((n + 3))) ${IA_ADDR[$h]:-by host name}|$((n + 4))) $([ -n "${IA_PW[$h]+x}" ] && echo entered || echo 'not entered')")
      sel+=("ex:$i:port" "ex:$i:user" "ex:$i:addr" "ex:$i:pw"); n=$((n + 4))
    done
    [ ${#IA_NEW[@]} -eq 0 ] || rows+=("New nodes")
    for i in "${!IA_NEW[@]}"; do
      IFS=: read -r r h p u <<< "${IA_NEW[$i]}"
      rows+=("|$((n + 1))) $h|$((n + 2))) $r|$((n + 3))) $p|$((n + 4))) $u|$((n + 5))) ${IA_ADDR[$h]:-by host name}|$((n + 6))) $([ -n "${IA_PW[$h]+x}" ] && echo entered || echo 'not entered')")
      sel+=("new:$i:host" "new:$i:role" "new:$i:port" "new:$i:user" "new:$i:addr" "new:$i:pw"); n=$((n + 6))
    done
    echo
    if [ "$m" = file ]; then ia_say "  ${C_B}The values for this run$C_0 (from the input file and your answers)"; else ia_say "  ${C_B}The values for the check of all nodes$C_0"; fi
    w=(0 0 0 0 0 0 0)
    for line in "${rows[@]}"; do
      [[ $line == "|"* ]] || continue
      IFS='|' read -r -a c <<< "$line"
      for j in 1 2 3 4 5 6; do [ ${#c[j]} -le "${w[j]}" ] || w[j]=${#c[j]}; done
    done
    for line in "${rows[@]}"; do
      if [[ $line != "|"* ]]; then ia_say "  $line"; continue; fi
      IFS='|' read -r -a c <<< "$line"
      printf '    %-*s  %-*s  %-*s  %-*s  %-*s  %s\n' "${w[1]}" "${c[1]}" "${w[2]}" "${c[2]}" "${w[3]}" "${c[3]}" "${w[4]}" "${c[4]}" "${w[5]}" "${c[5]}" "${c[6]}"
    done
    ia_say "  Options"
    for o in nr:--name-resolution ha:--no-start-ha tl:--transfer-limit-mb bk:--backup-path rbk:--remote-backup-path; do
      opt=${o#*:} o=${o%%:*}
      case $o in
        nr) lab="Where CUBRID reads the host names" val=$IA_NR ;;
        ha) lab="Start HA on the new nodes at the end" val=$([ "$IA_HA" = n ] && echo no || echo yes) ;;
        tl) lab="Maximum speed of each backup transfer" val=$([ "$IA_TL" = 0 ] && echo "no limit" || echo "$IA_TL MB per second") ;;
        bk) lab="Backup folder on this server" val=${IA_BK:-\$CUBRID_DATABASES} ;;
        rbk) lab="Backup folder on the new nodes" val=${IA_RBK:-\$CUBRID_DATABASES of each node} ;;
      esac
      if ia_given "$opt"; then ia_say "    $lab: given on the command line ($opt)"
      else n=$((n + 1)); sel+=("opt:$o:"); ia_say "    $n) $lab: $val"; fi
    done
    ia_ask v "  Enter a number to change that value, press Enter to $([ "$m" = file ] && echo "go on" || echo "check all nodes"), or enter n to stop." ""
    case $v in
      "") return 0 ;;
      n|N) ia_logout; ia_forget; ia_say "Stopped. Nothing was changed."; exit 0 ;;
    esac
    if ! [[ $v =~ ^[0-9]+$ ]] || [ "$((10#$v))" -lt 1 ] || [ "$((10#$v))" -gt $n ]; then
      ia_say "  The answer \"$v\" is not valid. Enter a number from 1 to $n, press Enter, or enter n."; continue
    fi
    IFS=: read -r k i f <<< "${sel[$((10#$v - 1))]}"
    if [ "$k" = opt ]; then ia_ask_opt "$i"; ia_opt_args; continue; fi
    ia_change "$k" "$i" "$f"
    if [ "$m" = check ]; then
      ia_check_node "$k" "$i"; rc=$?
      [ $rc -ne 1 ] || return 1
      if [ $rc -eq 2 ]; then
        IA_NEW=("${IA_NEW[@]}")
        [ ${#IA_NEW[@]} -gt 0 ] || { ia_say "  No new node is left to add. Stopped. Nothing was changed."; return 1; }
      fi
    fi
  done
}
# ia_codes <job dir>: the error codes of a job (its job file and check.json)
ia_codes() {
  local it
  sed -n 's/^error=//p' "$1/job" 2>/dev/null | head -n 1
  [ -f "$1/check.json" ] && ia_jv errors < "$1/check.json" | ia_items | while IFS= read -r it; do ia_get "$it" code; done
}
# ia_node_failed <ex|new> <index> <host> <job dir>: what to do after a failed check of a node. A cause that one value
# fixes asks that value (the default choice); otherwise the default is to check again. 0 check again, 2 the new node is
# left out, 1 stop.
ia_node_failed() {
  local k=$1 i=$2 h=$3 c f="" w d=1 n v
  c=" $IA_LFAIL $(ia_codes "$4" | tr '\n' ' ') "
  [[ $c != *" hostkey_mismatch "* ]] || unset "IA_FP[$h]"   # the key changed: checking again asks its fingerprint
  case $c in
    *" name_unresolved "*) f=addr w="Enter the IP address of $h again" ;;
    *" port_refused "*|*" port_timeout "*) f="port addr" w="Enter the SSH port and the IP address of $h again" ;;
    *" account_no_shell "*|*" remote_shell_failed "*|*" cubrid_not_found "*) f=user w="Enter the OS user for $h again" ;;
  esac
  if [ -n "$f" ]; then d=2; else w="Change the connection settings of $h"; fi
  echo
  ia_say "  What do you want to do?"
  ia_say "    1. Check $h again. If the cause is on the node, fix it first."
  ia_say "    2. $w, then check it again."
  n=3
  [ "$k" = ex ] || { ia_say "    3. Leave out $h. It is not added."; n=4; }
  ia_say "    $n. Stop. Nothing was changed."
  while :; do
    ia_ask v "  Enter a number from 1 to $n." "$d"
    case $v in
      1) return 0 ;;
      2) break ;;
      "$n") ia_say "Stopped. Nothing was changed."; return 1 ;;
      3) unset "IA_NEW[$i]" "IA_ADDR[$h]" "IA_FP[$h]" "IA_PW[$h]" "IA_AUTH[$h]" "IA_PORT[$h]" "IA_USER[$h]" "IA_IPGIVEN[$h]"
         ia_say "  $h is left out."; return 2 ;;
    esac
    ia_say "  The answer \"$v\" is not valid. Enter a number from 1 to $n."
  done
  if [ -z "$f" ]; then f="port user addr"; [ "$k" = ex ] || f="role host $f"; fi
  [ -z "$IA_PREP" ] || IA_LATE=1   # values of the table of an input file changed: the table is shown again before stage 4
  ia_ask_node "$k" "$i" "$f" again
}

# ---- the options: asked once, then again (those that failed) when a check fails
IA_NR="" IA_HA="" IA_TL="" IA_BK="" IA_RBK=""
# ia_ask_opt <nr|ha|tl|bk|rbk>: one option asked, the earlier value as the default (3 for "<")
ia_ask_opt() {
  case $1 in
    nr) ia_wrap 2 "CUBRID needs the IP address of each node's host name. It can read them from /etc/hosts (or DNS) or from \$CUBRID/conf/cubrid_hosts.conf."
        ia_wrap 2 "auto: use cubrid_hosts.conf if this server is not in HA yet or a node already uses that file; otherwise use /etc/hosts as now, and write nothing."
        ia_wrap 2 "cubrid_hosts: write the host names into cubrid_hosts.conf on every node. If the HA group uses /etc/hosts now, the whole group must be restarted."
        ia_askv IA_NR "  Which one do you want to use, auto or cubrid_hosts?" "${IA_NR:-auto}" ia_nameres_ok "auto or cubrid_hosts" ;;
    ha) ia_yn "  Do you want to start HA on the new nodes at the end?" "${IA_HA:-y}"
        case $? in 0) IA_HA=y ;; 1) IA_HA=n ;; *) return 3 ;; esac ;;
    tl) ia_askv IA_TL "  What is the maximum speed of each backup transfer, in MB per second? Enter 0 for no limit." "${IA_TL:-16}" ia_limit_ok "a whole number of MB per second, or 0 for no limit" ;;
    bk) ia_askc IA_BK "  In which folder on this server should the backup be created?" "Press Enter to use \$CUBRID_DATABASES." "use \$CUBRID_DATABASES" "$IA_BK" ia_path_ok "an absolute path such as /data/backup" ;;
    rbk) ia_askc IA_RBK "  In which folder on the new nodes should the backup be stored?" "Press Enter to use \$CUBRID_DATABASES of each node." "use \$CUBRID_DATABASES of each node" "$IA_RBK" ia_path_ok "an absolute path such as /data/backup" ;;
  esac
}
# ia_ask_opts <all | names and/or paths>: the options asked together ("<" goes back among them; all: what the input
# file gives is taken), then IA_OPT
ia_ask_opts() {
  local fl=() t=() j=0 rc o f key opt
  for o in nr:name_resolution:--name-resolution ha:start_ha:--no-start-ha tl:transfer_limit_mb:--transfer-limit-mb bk:backup_path:--backup-path rbk:remote_backup_path:--remote-backup-path; do
    IFS=: read -r f key opt <<< "$o"
    ! ia_given "$opt" || continue
    if [ "$1" = all ]; then
      if ia_in "$key"; then
        case $f in nr) IA_NR=${IA_IN[$key]} ;; ha) IA_HA=${IA_IN[$key]:0:1} ;; tl) IA_TL=${IA_IN[$key]} ;; bk) IA_BK=${IA_IN[$key]} ;; rbk) IA_RBK=${IA_IN[$key]} ;; esac
        t+=("$key = ${IA_IN[$key]}")
      else fl+=("$f"); fi
    else
      [[ " $1 " != *" names "* || $f != nr ]] || fl+=(nr)
      [[ " $1 " != *" paths "* ]] || { [ "$f" != bk ] && [ "$f" != rbk ]; } || fl+=("$f")
    fi
  done
  IA_BACKOK=1
  while [ $j -lt ${#fl[@]} ]; do
    ia_ask_opt "${fl[j]}"; rc=$?
    if [ $rc -eq 3 ]; then
      if [ $j -eq 0 ]; then ia_noback; else j=$((j - 1)); fi
      continue
    fi
    j=$((j + 1))
  done
  IA_BACKOK=""
  [ ${#t[@]} -eq 0 ] || ia_wrap 2 "From the input file: $(printf '%s, ' "${t[@]}" | sed 's/, $//')"
  ia_opt_args
}
ia_opt_args() {
  IA_OPT=()
  ia_given --name-resolution || IA_OPT+=(--name-resolution "$IA_NR")
  ia_given --no-start-ha || [ "$IA_HA" != n ] || IA_OPT+=(--no-start-ha)
  ia_given --transfer-limit-mb || IA_OPT+=(--transfer-limit-mb "$IA_TL")
  ia_given --backup-path || [ -z "$IA_BK" ] || IA_OPT+=(--backup-path "$IA_BK")
  ia_given --remote-backup-path || [ -z "$IA_RBK" ] || IA_OPT+=(--remote-backup-path "$IA_RBK")
}
# ia_opts_failed <job dir>: which options to ask again by the codes of a failed check or plan ("names", "paths",
# both, or nothing when no option caused it)
ia_opts_failed() {
  local c g=""
  c=$(ia_codes "$1" | tr '\n' ' ')
  case " $c " in *" hosts_"*|*" restart_needed_for_names "*|*" name_"*) g=names ;; esac
  case " $c " in *" no_room "*|*" not_writable "*|*" transfer_failed "*) g+="${g:+ }paths" ;; esac
  printf '%s\n' "$g"
}
ia_full_args() {   # every node, the asked options: check_options, plan and run
  local s nodes=() ips=()
  for s in "${IA_EX[@]}"; do nodes+=(--existing "$s"); done
  for s in "${IA_NEW[@]}"; do nodes+=(--new "$s"); done
  mapfile -t IA_HS < <(ia_hosts)
  mapfile -t ips < <(ia_ip_args "${IA_HS[@]}")
  IA_ARGS=("${IA_REST[@]}" "${IA_DBARGS[@]}" "${nodes[@]}" "${ips[@]}" "${IA_OPT[@]}")
}
# ia_check_node <ex|new> <index>: the check of one node, again while the user wants (the stage shows the banner and
# asks to go on before the first check); 2 when a new node was left out
ia_check_node() {
  local s h a jd rc hs
  while :; do
    if [ "$1" = ex ]; then s=${IA_EX[$2]}; h=${s%%:*}; a=(--existing "$s")
    else s=${IA_NEW[$2]}; h=${s#*:}; h=${h%%:*}; a=(--new "$s"); fi
    jd=$(ia_newjob) || return 1
    mapfile -t hs < <(ia_ip_args "$h")
    IA_ARGS=("${IA_REST[@]}" "${IA_DBARGS[@]}" "${a[@]}" "${hs[@]}")
    ia_job check_node "$jd" "$h"; rc=$?
    ia_check_show "$jd"
    [ $rc -eq 0 ] && return 0
    ia_node_failed "$1" "$2" "$h" "$jd"; rc=$?
    [ $rc -eq 0 ] || return $rc
  done
}

# ia_ask_dbs: the databases of a single server to put into HA (IA_DBS; the earlier answer is the default)
ia_ask_dbs() {
  local v
  ia_say "  This server is not in HA yet. The databases on this server are: $(awk 'NF && $1 !~ /^#/ { printf "%s ", $1 }' "$CUBRID_DATABASES/databases.txt" 2>/dev/null)"
  ia_askv v "  Which databases do you want to put into HA? Separate the names with spaces." "${IA_DBS[*]}" ia_dbs_ok "one or more database names separated by spaces"
  read -r -a IA_DBS <<< "$v"
}
# ---- the input file (--input-file)
ia_in() { [ -n "${IA_IN[$1]+x}" ]; }
ia_in_key() {   # ia_in_key <key>: a key the file may have
  local h
  case $1 in
    db|new_nodes|name_resolution|start_ha|transfer_limit_mb|backup_path|remote_backup_path) return 0 ;;
    pk_user.*|pk_password.*|dba_password.*) ia_name "${1#*.}" ;;
    node.*.role|node.*.port|node.*.user|node.*.address|node.*.password) h=${1#node.}; ia_name "${h%.*}" ;;
    *) return 1 ;;
  esac
}
ia_in_ok() {   # ia_in_ok <key> <value>: the same checks as the answers (a password is any text)
  local h a=()
  case $1 in
    db) ia_dbs_ok "$2" ;;
    new_nodes) read -r -a a <<< "$2"; [ ${#a[@]} -gt 0 ] || return 1
               for h in "${a[@]}"; do ia_name "$h" || return 1; done
               [ -z "$(printf '%s\n' "${a[@]}" | sort | uniq -d)" ] ;;
    node.*.role) ia_role_ok "$2" ;;
    node.*.port) ia_port "$2" ;;
    node.*.user) ia_name "$2" ;;
    node.*.address) ia_addr_ok "$2" ;;
    name_resolution) ia_nameres_ok "$2" ;;
    start_ha) [ "$2" = yes ] || [ "$2" = no ] ;;
    transfer_limit_mb) ia_limit_ok "$2" ;;
    backup_path|remote_backup_path) ia_path_ok "$2" ;;
    pk_user.*) ia_user_ok "$2" ;;
    *) return 0 ;;
  esac
}
ia_in_what() {   # ia_in_what <key>: what to enter, as the question says it
  case $1 in
    db) echo "one or more database names separated by spaces" ;;
    new_nodes) echo "the host names of the new nodes separated by spaces, each once, made of letters, digits, '.', '_' or '-'" ;;
    node.*.role) echo "slave or replica" ;;
    node.*.port) echo "a port number from 1 to 65535, for example 22" ;;
    node.*.user) echo "a user name made of letters, digits, '.', '_' or '-'" ;;
    node.*.address) echo "an IPv4 address such as 192.0.2.12, or leave it empty to connect by host name" ;;
    name_resolution) echo "auto or cubrid_hosts" ;;
    start_ha) echo "yes or no" ;;
    transfer_limit_mb) echo "a whole number of MB per second, or 0 for no limit" ;;
    backup_path|remote_backup_path) echo "an absolute path such as /data/backup, or leave it empty" ;;
    pk_user.*) echo "a user name, or leave it empty to skip the check" ;;
  esac
}
# ia_in_errors <problem...>: the problems of the input file in the order of their lines; 1 when there is none
ia_in_errors() {
  [ $# -gt 0 ] || return 1
  printf 'ha_task.sh: the input file %s has these problems:\n' "$IA_IF" >&2
  printf '%s\n' "$@" | sort -t ' ' -k2,2n | sed 's/^/  /' >&2
  printf 'Fix the input file and run the command again.\n' >&2
}
# ia_read_file <file>: the keys and values of the file in IA_IN (their lines in IA_INL); 1 with the problems shown.
# A key with "password" is taken only from a regular file of this account that nobody else may read or write (600 or
# 400), as the descriptor it is read from shows (the type from the mode bits: stat names it in the locale's language).
ia_read_file() {
  local f=$1 fd line n=0 k v e=() st o m t pw=0 h nn s
  [ -n "$f" ] || { ia_err "The option --input-file has no file name. Give it as --input-file=<file>."; return 1; }
  [ -f "$f" ] || { ia_err "The input file $f was not found, or it is not a regular file."; return 1; }
  { exec {fd}<"$f"; } 2>/dev/null || { ia_err "The input file $f could not be read. Check its permissions."; return 1; }
  st=$(stat -L -c '%u %a %f' "/dev/fd/$fd" 2>/dev/null)
  while IFS= read -r line <&"$fd" || [ -n "$line" ]; do
    n=$((n + 1)); line=${line%$'\r'}
    [[ $line =~ ^[[:space:]]*(#|$) ]] && continue
    if [[ $line != *=* ]]; then e+=("line $n: there is no '=' in this line. Write each value as key = value."); continue; fi
    k=${line%%=*} v=${line#*=}
    k=${k#"${k%%[![:space:]]*}"}; k=${k%"${k##*[![:space:]]}"}
    v=${v#"${v%%[![:space:]]*}"}; v=${v%"${v##*[![:space:]]}"}
    if ! ia_in_key "$k"; then
      case $k in
        node.*|pk_user.*|pk_password.*|dba_password.*) [[ $k =~ ^[A-Za-z0-9._-]+$ ]] && e+=("line $n: the key $k is not known. See the list of keys.") || e+=("line $n: the key is not known. See the list of keys.") ;;
        *) e+=("line $n: the key is not known. See the list of keys.") ;;
      esac
      continue
    fi
    if [ -n "${IA_INL[$k]:-}" ]; then e+=("line $n: $k is given again (first on line ${IA_INL[$k]}). Give each key once."); continue; fi
    IA_IN[$k]=$v IA_INL[$k]=$n
    [[ $k != *password* ]] || pw=1
    ia_in_ok "$k" "$v" || e+=("line $n: $k: the value is not valid. Enter $(ia_in_what "$k").")
  done
  exec {fd}<&-
  line="" v=""
  if [ $pw = 1 ]; then
    read -r o m t <<< "$st"
    if [[ ! $t =~ ^[0-9a-f]+$ ]] || (( (16#$t & 16#F000) != 16#8000 )) || [ "$o" != "$(id -u)" ] || [[ ! $m =~ ^[0-7]+$ ]] || (( 8#$m & 8#077 )); then
      for k in "${!IA_IN[@]}"; do IA_IN[$k]=""; done; IA_IN=() IA_INL=()
      ia_err "The input file $f has passwords, so it has to be a regular file of $IA_ME that nobody else can read or write (mode 600 or 400). It is owned by uid ${o:-unknown} with mode ${m:-unknown}. Change it with chown $IA_ME and chmod 600, then run the command again."
      return 1
    fi
  fi
  # the command line and the file give a value in one place only
  nn=" ${IA_IN[new_nodes]:-} "
  ! ia_in db || [ ${#IA_DBS[@]} -eq 0 ] || e+=("line ${IA_INL[db]}: db is also given with --db on the command line. Give it in one place.")
  ! ia_in new_nodes || [ ${#IA_NEW[@]} -eq 0 ] || e+=("line ${IA_INL[new_nodes]}: new_nodes is also given with --new on the command line. Give it in one place.")
  for k in name_resolution:--name-resolution start_ha:--no-start-ha transfer_limit_mb:--transfer-limit-mb backup_path:--backup-path remote_backup_path:--remote-backup-path; do
    ! ia_in "${k%%:*}" || ! ia_given "${k#*:}" || e+=("line ${IA_INL[${k%%:*}]}: ${k%%:*} is also given with ${k#*:} on the command line. Give it in one place.")
  done
  for k in "${!IA_IN[@]}"; do
    case $k in
      node.*)
        h=${k#node.}; h=${h%.*}
        [[ $k != *.role || $nn == *" $h "* ]] || e+=("line ${IA_INL[$k]}: $k: $h is not in new_nodes, and only a new node has a role.")
        for s in "${IA_EX[@]}" "${IA_NEW[@]}"; do
          s=${s#slave:}; s=${s#replica:}
          [ "${s%%:*}" != "$h" ] || e+=("line ${IA_INL[$k]}: $k: $h is also given with --existing or --new on the command line. Give it in one place.")
        done
        [[ $k != *.address ]] || [ -z "${IA_IPGIVEN[$h]:-}" ] || e+=("line ${IA_INL[$k]}: $k is also given with --node-ip on the command line. Give it in one place.") ;;
      pk_password.*)
        [ -n "${IA_IN[pk_user.${k#*.}]:-}" ] || e+=("line ${IA_INL[$k]}: $k is given without a user in pk_user.${k#*.}.") ;;
    esac
  done
  if ia_in_errors "${e[@]}"; then ia_forget; IA_INL=(); return 1; fi
}
# ia_in_after <hosts of the HA group> | ia_in_dbs: the hosts and databases of the file that this work does not have
ia_in_hosts() {
  local k h e=() hs=" $* " nn=" ${IA_IN[new_nodes]:-} "
  for k in "${!IA_IN[@]}"; do
    case $k in node.*) h=${k#node.}; h=${h%.*}
      [[ $nn == *" $h "* || $hs == *" $h "* ]] || e+=("line ${IA_INL[$k]}: $k: $h is not in new_nodes and not a node of the HA group of this server.") ;;
    esac
  done
  ! ia_in_errors "${e[@]}"
}
ia_in_dbs() {
  local k d e=()
  for k in "${!IA_IN[@]}"; do
    case $k in pk_user.*|pk_password.*|dba_password.*) d=${k#*.}
      [[ " ${IA_DLIST[*]} " == *" $d "* ]] || e+=("line ${IA_INL[$k]}: $k: $d is not one of the databases of this work (${IA_DLIST[*]}).") ;;
    esac
  done
  ! ia_in_errors "${e[@]}"
}
# ia_in_node <ex|new> <index>: the values of a node that the file gives (shown), the others in IA_MISS to be asked
ia_in_node() {
  local k=$1 i=$2 r="" h p u t=() m=""
  if [ "$k" = ex ]; then IFS=: read -r h p u <<< "${IA_EX[$i]}"; else IFS=: read -r r h p u <<< "${IA_NEW[$i]}"; fi
  if [ "$k" = new ]; then if ia_in "node.$h.role"; then r=${IA_IN[node.$h.role]}; t+=("role $r"); else m+=" role"; fi; fi
  if ia_in "node.$h.port"; then p=${IA_IN[node.$h.port]}; t+=("SSH port $p"); else m+=" port"; fi
  if ia_in "node.$h.user"; then u=${IA_IN[node.$h.user]}; t+=("OS user $u"); else m+=" user"; fi
  if ia_in "node.$h.address"; then
    if [ -n "${IA_IN[node.$h.address]}" ]; then IA_ADDR[$h]=${IA_IN[node.$h.address]}; t+=("IP address ${IA_ADDR[$h]}")
    else unset "IA_ADDR[$h]"; t+=("no IP address (by host name)"); fi
  else m+=" addr"; fi
  if ia_in "node.$h.password"; then IA_PW[$h]=${IA_IN[node.$h.password]}; t+=("the OS password"); fi
  ia_node_from "$h" "$p" "$u"
  if [ "$k" = ex ]; then IA_EX[$i]="$h:$p:$u"; else IA_NEW[$i]="$r:$h:$p:$u"; fi
  [ ${#t[@]} -eq 0 ] || ia_wrap 2 "From the input file: $(printf '%s, ' "${t[@]}" | sed 's/, $//')"
  IA_MISS=${m# }
}
ia_main() {
  local a v s h r p u jd st info rc it f i
  IA_DBARGS=() IA_HS=() IA_EXROLE=()
  trap ia_quit INT
  [ -t 0 ] && [ -t 1 ] || { ia_err "--interactive must be run in a terminal. Do not redirect its input or output."; return 2; }
  [ -n "${CUBRID:-}" ] || { ia_err "The environment variable CUBRID is not set. Load the CUBRID environment and run the command again."; return 2; }
  IA_NS=$CUBRID/share/scripts/ha/ha_task.sh
  [ -f "$IA_NS" ] || { ia_err "The file $IA_NS was not found. Check that the environment variable CUBRID points to the CUBRID installation folder."; return 2; }
  command -v setsid >/dev/null 2>&1 || { ia_err "The setsid command was not found on this server. Install the util-linux package and run the command again."; return 2; }
  IA_SHA=$(sha256sum "$IA_NS" | cut -c1-64)
  IA_ROOT=$CUBRID/tmp/ha_add_nodes
  mkdir -p "$IA_ROOT" || { ia_err "The folder $IA_ROOT could not be created. Check the free space and the permissions of \$CUBRID/tmp."; return 2; }
  # the nodes and databases are asked about and logged in to here; the other options go to every stage as given
  while [ $# -gt 0 ]; do
    case $1 in
      --new|--existing|--node-ip|--db)
        [ $# -ge 2 ] || { ia_err "The option $1 has no value. Enter a value after it."; return 2; }
        case $1 in
          --new) IFS=: read -r r h p u <<< "$2"
                 [ -n "$u" ] || { ia_err "The value of --new is not valid. Use the form <slave|replica>:<host>:<port>:<user>, for example slave:node2:22:cubrid."; return 2; }
                 IA_NEW+=("$2"); ia_node_from "$h" "$p" "$u" ;;
          --existing) IFS=: read -r h p u <<< "$2"
                 [ -n "$u" ] || { ia_err "The value of --existing is not valid. Use the form <host>:<port>:<user>, for example node1:22:cubrid."; return 2; }
                 IA_EX+=("$2"); ia_node_from "$h" "$p" "$u" ;;
          --node-ip) IA_ADDR[${2%%=*}]=${2#*=} IA_IPGIVEN[${2%%=*}]=1 ;;
          --db) IA_DBS+=("$2") ;;
        esac
        shift 2 ;;
      --interactive) shift ;;
      --input-file=*) IA_IF=${1#--input-file=} IA_IFSET=1; shift ;;
      --input-file) [ $# -ge 2 ] || { ia_err "The option --input-file has no file name. Give it as --input-file=<file>."; return 2; }
                    IA_IF=$2 IA_IFSET=1; shift 2 ;;
      --job-dir|--ssh-config|--node-script-sha256|--cms-port|--dba-passwords-fd5|--db-accounts-fd5|--abandon-node|--overwrite-changed|--confirm-abandon-unchecked)
        ia_err "The option $1 cannot be used with --interactive. Remove it and run the command again."; return 2 ;;
      *) IA_REST+=("$1"); shift ;;
    esac
  done
  local dbs_given=${#IA_DBS[@]}
  if [ -n "$IA_IFSET" ]; then
    ia_read_file "$IA_IF" || return 2
    ! ia_in db || read -r -a IA_DBS <<< "${IA_IN[db]}"
  fi
  ia_colors
  echo
  ia_wrap 0 "${C_B}HA nodes$C_0: adds slave and replica nodes to the HA group of this server. If this server does not use HA yet, it is first set up as the HA master." 0
  ia_say "Running on $(uname -n) as $IA_ME."
  [ -z "$IA_IFSET" ] || ia_wrap 0 "The answers are read from the input file $IA_IF. What it does not give is asked." 0
  ia_stages

  # 1 this server
  ia_banner 1 "Check this server" "This stage checks the state of this server, its HA group, its databases and the backup folder. Nothing is changed."
  ia_go
  while :; do
    jd=$(ia_newjob) || return 1
    IA_DBARGS=(); for s in "${IA_DBS[@]}"; do IA_DBARGS+=(--db "$s"); done
    IA_ARGS=("${IA_REST[@]}" "${IA_DBARGS[@]}")
    ia_job check_server "$jd"; rc=$?
    info=$(cat "$jd/check.json" 2>/dev/null)
    st=$(ia_get "$info" state)
    ia_check_show "$jd"
    [ $rc -eq 0 ] && break
    # a single server: the databases to put into HA (asked, or asked again when the check refused them)
    if [ "$st" = single ] && [ "$dbs_given" = 0 ]; then
      [ ${#IA_DBS[@]} -eq 0 ] || ia_yn "  Do you want to check this server again? You can keep or change the databases." y || return 1
      ia_ask_dbs
    else
      ia_yn "  Do you want to check this server again after you fix the cause?" y || return 1
    fi
  done
  IA_SRVST=$st IA_GROUP=$(ia_get "$info" ha_group)
  echo
  case $st in
    single) ia_wrap 2 "This server ($(uname -n)) is not in an HA group yet. Its CUBRID version is $(ia_get "$info" version)." ;;
    master) ia_wrap 2 "This server ($(uname -n)) is the master of the HA group $IA_GROUP. Its CUBRID version is $(ia_get "$info" version)." ;;
    *) ia_wrap 2 "This server ($(uname -n)) is the $st in the HA group $IA_GROUP. The master is $(ia_get "$info" master_host), and the CUBRID version is $(ia_get "$info" version)." ;;
  esac
  if [ "$st" = single ]; then IA_DLIST=("${IA_DBS[@]}"); else mapfile -t IA_DLIST < <(ia_list "$info" ha_db_list); fi
  ia_wrap 2 "These databases will be in HA after the run: ${IA_DLIST[*]}"
  # the primary key check: an account per database, asked once, used by this check and the plan
  [ -z "$IA_IFSET" ] || ia_in_dbs || return 2
  ia_wrap 2 "HA replicates only tables that have a primary key. A database user can check the tables of each database."
  for s in "${IA_DLIST[@]}"; do ia_ask_pk "$s"; done
  # a database whose check could not log in (pk_check_failed): its user asked again while the user wants
  while [ ${#IA_ACC[@]} -gt 0 ]; do
    jd=$(ia_newjob) || return 1
    ia_say "  This server will now be checked again, including the primary keys of the tables."
    ia_job check_server "$jd"
    ia_check_show "$jd"
    f=$(ia_jv warnings < "$jd/check.json" 2>/dev/null | ia_items | while IFS= read -r it; do [ "$(ia_get "$it" code)" != pk_check_failed ] || ia_get "$it" message; done | sed 's/:.*//' | sort -u | tr '\n' ' ')
    f=${f% }
    [ -n "$f" ] || break
    ia_yn "  The primary keys of $f could not be checked. Do you want to enter the database user again?" y || break
    for s in $f; do u=$(ia_acc_user "$s"); ia_acc_drop "$s"; ia_ask_pk "$s" "$u"; done
  done

  # the nodes: the group's own (as check_server named them, unless given with --existing) and the new ones of the file
  a=0; [ ${#IA_EX[@]} -gt 0 ] && a=1   # given with --existing: not asked
  if [ $a = 0 ] && [ "$st" != single ]; then
    while IFS= read -r it; do
      i=${#IA_EX[@]}
      IA_EX[$i]="$(ia_get "$it" host)::" IA_EXROLE[$i]=$(ia_get "$it" role)
    done < <(printf '%s' "$info" | ia_jv group_nodes | ia_items)
  fi
  if [ -n "$IA_IFSET" ]; then
    v=(); for s in "${IA_EX[@]}"; do v+=("${s%%:*}"); done
    ia_in_hosts "${v[@]}" || return 2
  fi
  if ia_in new_nodes; then for h in ${IA_IN[new_nodes]}; do IA_NEW+=(":$h::"); done; IA_NEWF=1; fi
  # an input file: what it does not give is asked now, then every value is shown once; the stages then ask no values
  if [ -n "$IA_IFSET" ]; then
    echo; ia_wrap 2 "The values that the input file does not give are asked now. Then all values are shown together before the checks."
    if [ $a = 0 ]; then
      for i in "${!IA_EX[@]}"; do
        h=${IA_EX[$i]%%:*}
        echo; ia_say "  $C_B$h${IA_EXROLE[$i]:+ (${IA_EXROLE[$i]})}, existing node $((i + 1)) of ${#IA_EX[@]}$C_0"
        ia_in_node ex "$i"; [ -z "$IA_MISS" ] || ia_ask_node ex "$i" "$IA_MISS"
      done
    fi
    if [ -n "$IA_NEWF" ]; then
      for i in "${!IA_NEW[@]}"; do
        s=${IA_NEW[$i]#*:}; r=${IA_IN[node.${s%%:*}.role]:-}
        echo; ia_say "  $C_B${s%%:*}${r:+ ($r)}, new node $((i + 1)) of ${#IA_NEW[@]}$C_0"
        ia_in_node new "$i"; [ -z "$IA_MISS" ] || ia_ask_node new "$i" "$IA_MISS"
      done
    fi
    echo; ia_ask_opts all
    ia_review_all file
    IA_PREP=1
  fi

  # 2 existing nodes: each asked about (unless given), its values shown, then checked
  ia_banner 2 "Existing nodes" "This stage asks how to log in to each existing node of the HA group, then logs in to it and checks it. Nothing is changed."
  if [ ${#IA_EX[@]} -eq 0 ]; then
    ia_say "  This server is not in HA yet, so there are no existing nodes. This stage is skipped."
  fi
  for i in "${!IA_EX[@]}"; do
    h=${IA_EX[$i]%%:*}
    echo; ia_say "  $C_B$h${IA_EXROLE[$i]:+ (${IA_EXROLE[$i]})}, existing node $((i + 1)) of ${#IA_EX[@]}$C_0"
    if [ -z "$IA_PREP" ]; then
      [ $a = 1 ] || { ia_say "  The next questions are about the existing node $h (${IA_EXROLE[$i]:-node})."; ia_ask_node ex "$i" "port user addr"; }
      ia_review_node ex "$i"
    fi
    ia_check_node ex "$i" || return 1
  done

  # 3 new nodes: each one asked about, its values shown, and checked before the next
  ia_banner 3 "New nodes" "This stage asks for the new nodes one at a time. Each new node is logged in to and checked as soon as it is entered. Nothing is changed."
  if [ ${#IA_NEW[@]} -gt 0 ]; then   # given with --new or in new_nodes of the input file: not asked here
    v=${#IA_NEW[@]}
    for i in "${!IA_NEW[@]}"; do
      s=${IA_NEW[$i]#*:} r=${IA_NEW[$i]%%:*}
      echo; ia_say "  $C_B${s%%:*}${r:+ ($r)}, new node $((i + 1)) of $v$C_0"
      [ -n "$IA_PREP" ] || ia_review_node new "$i"
      ia_check_node new "$i"; rc=$?
      [ $rc -ne 1 ] || return 1
    done
    IA_NEW=("${IA_NEW[@]}")
    [ ${#IA_NEW[@]} -gt 0 ] || { ia_say "  No new node is left to add. Stopped. Nothing was changed."; return 1; }
  else
    while :; do
      i=${#IA_NEW[@]}
      echo
      IA_NEW[$i]=":::"
      f=role1; [ "$i" -gt 0 ] || f=role0
      ia_ask_node new "$i" "$f host port user addr" || { unset "IA_NEW[$i]"; break; }
      s=${IA_NEW[$i]#*:} r=${IA_NEW[$i]%%:*}
      ia_say "  $C_B${s%%:*} ($r), new node $((i + 1))$C_0"
      ia_review_node new "$i"
      IA_LATE=1
      ia_check_node new "$i"; rc=$?
      [ $rc -ne 1 ] || return 1
    done
  fi
  IA_IPGIVEN=()   # from here on an address is asked when a node is asked again

  # 3 options
  if [ -n "$IA_PREP" ]; then
    ia_banner 4 "Options" "All nodes are checked together with the options shown before. Nothing is changed in this stage."
    ia_opt_args
  else
    ia_banner 4 "Options" "The next questions are about where CUBRID reads the host names of the nodes, whether to start HA on the new nodes, the transfer limit and the backup folders. All nodes are then checked together. Nothing is changed in this stage."
    ia_ask_opts all
  fi
  f=1
  while :; do
    # the first check: every value shown (unless an input file showed them and no node was entered or changed after it)
    if [ $f = 1 ] && { [ -z "$IA_PREP" ] || [ -n "$IA_LATE" ]; }; then ia_review_all check || return 1; else ia_go; fi
    f=0
    ia_full_args
    jd=$(ia_newjob) || return 1
    ia_job check_options "$jd" "${IA_HS[@]}"; rc=$?
    ia_check_show "$jd"
    [ $rc -eq 0 ] && break
    v=$(ia_opts_failed "$jd")
    if [ -n "$v" ]; then
      ia_yn "  Do you want to change the options and check again?" y || return 1
      ia_ask_opts "$v"
    else
      ia_yn "  The options did not cause this. Do you want to check again after you fix the cause?" y || return 1
    fi
  done
  info=$(cat "$jd/check.json" 2>/dev/null)
  case $(ia_get "$info" name_resolution) in
    cubrid_hosts) ia_say "  The host names of the nodes will be read from cubrid_hosts.conf." ;;
    os_hosts) ia_say "  The host names of the nodes will be read from /etc/hosts (or DNS), as now." ;;
  esac
  case $(ia_get "$info" full_restart) in
    true) ia_say "  The whole HA group must be restarted." ;;
    false) ia_say "  The HA group does not need a full restart." ;;
  esac

  # 4 plan
  ia_banner 5 "Plan" "This stage runs the checks again for all nodes together and lists the steps of the run. Nothing is changed."
  while :; do
    ia_go
    ia_full_args
    jd=$(ia_newjob) || return 1
    printf '%s\n' "${IA_ARGS[@]}" > "$jd/args"
    ia_job plan "$jd" "${IA_HS[@]}"; rc=$?
    info=$(cat "$jd/plan" 2>/dev/null)
    if [ -f "$jd/steps" ]; then
      IA_TOTAL=$(wc -l < "$jd/steps")
      IA_NCHK=$(awk -F'\t' '$2 ~ /^(precheck|node_check_|preflight_)/ { n++ } END { print n + 0 }' "$jd/steps")
      echo
      ia_say "  ${C_B}The steps of the run$C_0"
      awk -F'\t' '{ w = $4; if ($5 != "") w = w (w != "" ? ", " : "") $5; printf "  %3d. %s%s\n", $1, $3, (w != "" ? " (" w ")" : "") }' "$jd/steps"
    fi
    ia_notes Warnings < <(ia_list "$info" warnings | sed 's/^/\o037/')
    [ $rc -eq 0 ] && break
    v=$(ia_opts_failed "$jd")
    if [ -n "$v" ]; then
      ia_yn "  Do you want to change the options and check again?" y || { IA_ACC=(); return 1; }
      ia_ask_opts "$v"
    else
      ia_yn "  The options did not cause this. Do you want to check again after you fix the cause?" y || { IA_ACC=(); return 1; }
    fi
  done
  IA_ACC=()

  # 5 run
  ia_banner 6 "Run" "This stage runs the steps listed above and changes the nodes. It first repeats the checks (steps 1 to $IA_NCHK), because the nodes may have changed since the plan. You can press Ctrl-C to cancel the run. You will then be asked whether to undo the changes."
  while IFS= read -r f; do
    case $f in
      confirm_master_restart) v="The running databases of this server will restart, and the service stops for a while." ;;
      confirm_other_db_restart) v="The other running databases of this server, which stay outside HA, will restart too." ;;
      confirm_new_node_db_restart) v="Other databases running on a new node will restart. They stay outside HA." ;;
      confirm_full_restart) v="Every node of the HA group will stop and then start again from the old master, and the service stops for a while." ;;
      confirm_old_records_removal) v="An earlier node with the same name left replication records on some nodes. They will be removed before the backup." ;;
      *) v="The plan needs your agreement to the following item: $f." ;;
    esac
    ia_yn "  $v Do you agree?" n k || { ia_forget; ia_say "Stopped. Nothing was changed."; return 0; }
    IA_CONF+=("--${f//_/-}")
  done < <(ia_list "$info" confirm_required)
  while IFS= read -r s; do
    if ia_in "dba_password.$s"; then p=${IA_IN[dba_password.$s]}
    else ia_secret p "  What is the password of the database user dba in $s? Press Enter if dba has no password. (The input is not shown.)"; fi
    IA_DBA+=("$s" "$p"); p=""
  done < <(ia_list "$info" dba_password_needed)
  ia_yn "  Do you want to run the steps now?" n k || { ia_forget; ia_say "Stopped. Nothing was changed."; return 0; }
  IA_ARGS=("${IA_ARGS[@]}" "${IA_CONF[@]}")
  while :; do
    jd=$(ia_newjob) || return 1
    printf '%s\n' "${IA_ARGS[@]}" > "$jd/args"
    ia_job run "$jd" "${IA_HS[@]}"; rc=$?
    [ -n "$IA_LFAIL" ] && [ ! -e "$jd/job" ] || break
    ia_yn "  The run did not start, because a login failed. Nothing was changed. Do you want to log in again? Fix the cause first." y || { ia_forget; ia_say "Stopped. Nothing was changed."; return 1; }
  done
  IA_DBA=()
  st=$(ia_jobval "$jd" status) f=0
  case $st in
    rolled_back) rc=3 ;;   # undone by the job itself (--auto-rollback)
    fail|cancelled|interrupted) ! ia_undo_left "$jd" || { ia_yn "  Do you want to undo the changes made by this run?" n k && f=1; } ;;
    # the job's own undo (--auto-rollback) did not finish: the same job can be rolled back again
    rollback_failed) ia_yn "  Do you want to try the undo again? Fix the cause on that node first." n k && f=1 ;;
  esac
  if [ $f = 1 ]; then
    ia_banner 6 "Undo the run" "This stage undoes the changes of the run, in reverse order."
    IA_ARGS=()
    while :; do
      IA_LFAIL=""
      ia_job rollback "$jd" "${IA_HS[@]}"
      if [ -n "$IA_LFAIL" ]; then
        ia_yn "  The undo did not start, because a login failed. Do you want to log in again? Fix the cause first." y || break
        continue
      fi
      [ "$(ia_jobval "$jd" status)" = rollback_failed ] || break
      ia_yn "  Do you want to try the undo again? Fix the cause on that node first." n k || break
    done
    rc=1; [ "$(ia_jobval "$jd" status)" = rolled_back ] && rc=3
  fi
  ia_summary "$jd"
  ia_forget
  return $rc
}
# ia_summary <run job folder>: what changed, from what this tool already has (the answers, the job file, its steps)
# ia_kept_master <run job folder>: a promotion to HA master that the undo keeps (it is undone only with
# --rollback-convert): its steps are still done after the rollback
ia_kept_master() { [ "$IA_SRVST" = single ] && awk -F'\t' '$2 ~ /^convert_/ && $6 == "done" { f = 1 } END { exit !f }' "$1/steps" 2>/dev/null; }
ia_kept_master_say() { ia_wrap 2 "This server ($(uname -n)) is still the master of the HA group $1, with the databases ${IA_DLIST[*]}. The promotion to HA master is not undone."; }
ia_summary() {
  local jd=$1 st s r h g added=() all=() n e
  st=$(ia_jobval "$jd" status)
  echo; ia_rule -
  ia_say "$C_B What changed$C_0"
  ia_rule -
  for s in "${IA_NEW[@]}"; do r=${s%%:*} h=${s#*:} h=${h%%:*}; added+=("$h ($r)"); done
  g=$IA_GROUP
  if [ "$IA_SRVST" = single ]; then
    g=cubrid; for (( n = 0; n < ${#IA_REST[@]}; n++ )); do [ "${IA_REST[$n]}" != --ha-group ] || g=${IA_REST[$((n + 1))]:-cubrid}; done
  fi
  case $st in
    success)
      [ "$IA_SRVST" != single ] || ia_wrap 2 "This server ($(uname -n)) became the master of the HA group $g, with the databases ${IA_DLIST[*]}."
      ia_wrap 2 "Added to the HA group $g: $(printf '%s, ' "${added[@]}" | sed 's/, $//')."
      if [ "$IA_SRVST" = single ]; then all=("$(uname -n) (master)"); else all=("$(uname -n) ($IA_SRVST)"); fi
      for n in "${!IA_EX[@]}"; do all+=("${IA_EX[$n]%%:*}${IA_EXROLE[$n]:+ (${IA_EXROLE[$n]})}"); done
      all+=("${added[@]}")
      ia_wrap 2 "The HA group $g now has: $(printf '%s, ' "${all[@]}" | sed 's/, $//')."
      s=$(ia_jobval "$jd" kept); [ -z "$s" ] || ia_wrap 2 "The old database folders were renamed and not deleted. They are at: $s"
      ;;
    rolled_back)
      if ia_kept_master "$jd"; then
        ia_wrap 2 "No node was added. The changes for the new nodes were undone."
        ia_kept_master_say "$g"
      else
        ia_wrap 2 "No node was added. The changes of the run were undone, so the HA group is as it was before the run."
      fi ;;
    rollback_failed)
      ia_wrap 2 "No node was added. The undo did not finish, so some changes of the run are still on the nodes."
      ! ia_kept_master "$jd" || ia_kept_master_say "$g"
      e=$(ia_jobval "$jd" error_action)
      [ -z "$e" ] || ia_wrap 2 "What to do next: $e" ;;
    *)
      n=$(awk -F'\t' '$6 == "done" && $2 !~ /^(precheck|node_check_|preflight_)/ { n++ } END { print n + 0 }' "$jd/steps" 2>/dev/null)
      if [ "${n:-0}" = 0 ]; then
        ia_wrap 2 "No node was added, and the run changed nothing on the nodes."
      else
        ia_wrap 2 "No node was added. The run finished $n steps that change the nodes, and those changes are still there."
        e=$(ia_jobval "$jd" error_action)
        [ -z "$e" ] || ia_wrap 2 "What to do next: $e"
      fi ;;
  esac
  ia_wrap 2 "The job folder is $jd. Its log file has the details."
}
ia_main "$@"
rc=$?
ia_forget
exit $rc
}
fi

# =========================================================================== the job
{
PROG=ha_task.sh
# the manager runs this file from fd 3 (the descriptor it hashed): not passed on to the servers started here
exec 3<&-

# --------------------------------------------------------------------------- common helpers (both sides)

valid_name() { [[ $1 =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,254}$ ]]; }
valid_path() { [[ $1 =~ ^/[A-Za-z0-9._/-]*$ && $1 != *..* && ${#1} -gt 1 ]]; }
one_line() { local s=${1//$'\t'/ }; s=${s//$'\r'/}; printf '%s' "${s//$'\n'/ | }"; }
epoch() { date +%s; }

# start time of a process (field 22 of /proc/<pid>/stat)
proc_start() {
  local s
  s=$(cat "/proc/$1/stat" 2>/dev/null) || return 1
  s=${s##*) }
  set -- $s
  printf '%s' "${20}"
}

conf_get() {
  # as the engine reads it (ini_parse_line): blanks and CRs around a line, a key or a value dropped; section names
  # (but [@<db>]) and keys in any case; a value inside its quotes, or else up to a ';' or '#' comment
  awk -v sec="$2" -v key="$3" '
    function trim(s) { gsub(/^[ \t\r]+|[ \t\r]+$/, "", s); return s }
    function sec_name(s,  c) { s=substr(s, 2); sub(/\].*/, "", s); s=trim(s); c=substr(s, 1, 1)
                               if (c == "@" || c == "%") s=c trim(substr(s, 2)); return c == "@" ? s : tolower(s) }
    BEGIN { want=sec_name(sec); key=tolower(key) }
    { t=trim($0) }
    t == "" || t ~ /^#/ { next }
    t ~ /^\[.*\]$/ { cur=sec_name(t); next }
    cur == want { i=index(t, "="); if (i < 2 || tolower(trim(substr(t, 1, i-1))) != key) next
                  v=trim(substr(t, i+1)); q=substr(v, 1, 1)
                  if ((q == "\"" || q == "\047") && length(v) > 1 && substr(v, 2, 1) != q) { v=substr(v, 2); j=index(v, q); if (j) v=substr(v, 1, j-1) }
                  else { sub(/[;#].*/, "", v); v=trim(v); if (v == "\"\"" || v == "\047\047") v="" }
                  val=trim(v) }
    END { printf "%s", val }' "$1" 2>/dev/null
}

# all key=value pairs of one section, "key<TAB>value" lines
conf_pairs() {
  # read as conf_get reads a value (as the engine does); keys in lower case, in the order they first come
  awk -v sec="$2" '
    function trim(s) { gsub(/^[ \t\r]+|[ \t\r]+$/, "", s); return s }
    function sec_name(s,  c) { s=substr(s, 2); sub(/\].*/, "", s); s=trim(s); c=substr(s, 1, 1)
                               if (c == "@" || c == "%") s=c trim(substr(s, 2)); return c == "@" ? s : tolower(s) }
    BEGIN { want=sec_name(sec) }
    { t=trim($0) }
    t == "" || t ~ /^#/ { next }
    t ~ /^\[.*\]$/ { cur=sec_name(t); next }
    cur == want { i=index(t, "="); if (i < 2) next; k=tolower(trim(substr(t, 1, i-1)))
                  v=trim(substr(t, i+1)); q=substr(v, 1, 1)
                  if ((q == "\"" || q == "\047") && length(v) > 1 && substr(v, 2, 1) != q) { v=substr(v, 2); j=index(v, q); if (j) v=substr(v, 1, j-1) }
                  else { sub(/[;#].*/, "", v); v=trim(v); if (v == "\"\"" || v == "\047\047") v="" }
                  if (!(k in seen)) order[++n]=k; seen[k]=trim(v) }
    END { for (j=1; j<=n; j++) printf "%s\t%s\n", order[j], seen[order[j]] }' "$1" 2>/dev/null
}

# an ha_mode value as the engine takes it (ha_mode_words in any case, else a number 0-5): off, on (fail-back, role-change,
# 3, 4) or replica (5); empty when not set or not a value the engine takes
ha_mode_norm() {
  case ${1,,} in
    off|no|n|0|false) printf off ;;
    yes|y|1|true|on|fail-back|role-change|3|4) printf on ;;
    r|repl|replica|2|5) printf replica ;;
  esac
}
# the ha_mode cubrid_ha.conf sets for this host: [%<host>|*], then [%<host>|<user>] (read by the engine after its
# [common] while HA stays on; the engine takes the user from getlogin, here the account)
ha_host_mode() {
  local f="$CUBRID/conf/cubrid_ha.conf" h m="" v
  h=$(uname -n 2>/dev/null) && [ -n "$h" ] || return 0
  v=$(conf_get "$f" "[%$h|*]" ha_mode); [ -z "$v" ] || m=$v
  v=$(conf_get "$f" "[%$h|$(id -un)]" ha_mode); [ -z "$v" ] || m=$v
  printf '%s' "$m"
}
# ha_mode as the engine takes it (sysprm_load_and_init_internal), as off, on or replica (ha_mode_norm): cubrid.conf's
# ([@<db>] first, when a database is given); when that turns HA on, cubrid_ha.conf is read after it, and its ha_mode
# wins: [common], then the sections of this host while HA stays on
ha_mode_of() {
  local m="" v
  [ -n "${1:-}" ] && m=$(conf_get "$CUBRID/conf/cubrid.conf" "[@$1]" ha_mode)
  [ -n "$m" ] || m=$(conf_get "$CUBRID/conf/cubrid.conf" "[common]" ha_mode)
  m=$(ha_mode_norm "$m")
  if [ "$m" = on ] || [ "$m" = replica ]; then
    v=$(conf_get "$CUBRID/conf/cubrid_ha.conf" "[common]" ha_mode); [ -z "$v" ] || m=$(ha_mode_norm "$v")
    if [ "$m" = on ] || [ "$m" = replica ]; then v=$(ha_host_mode); [ -z "$v" ] || m=$(ha_mode_norm "$v"); fi
  fi
  printf '%s' "$m"
}


# --------------------------------------------------------------------------- orchestration (on this server, L)

umask 077
[ -n "${CUBRID:-}" ] || { echo "$PROG: CUBRID is not set" >&2; exit 2; }
NODE_SCRIPT_L="$CUBRID/share/scripts/ha/ha_task.sh"
CANCEL=0
IN_ROLLBACK=0
# D21: a cancel during the rollback (RB_CANCEL): the rollback stops before its next undo line, or at once in a start
# it waits for (that start is ended there); the job ends as rollback_cancelled
RB_CANCEL=0 RB_STOP_STEP="" RB_STOP_NODE=""

usage() { echo "usage: $PROG <check_server|check_node|check_options|plan|run|rollback|cleanup> --job-dir <dir> [--ssh-config <file>] --node-script-sha256 <hex> [options] (see the head of the file)"; }

ACTION=${1:-}
shift || true
case $ACTION in
  check_server|check_node|check_options|plan|run|rollback|cleanup) ;;
  -h|--help) usage; exit 0 ;;
  *) usage >&2; exit 2 ;;
esac
JOB_DIR="" SSH_CONFIG="" NODE_SHA="" MASTER_HOST="" HA_GROUP=cubrid HA_PORT_ID="" REPL_HOME="" BK_PATH="" RBK_PATH=""
CONFIRM_RESTART=0 CONFIRM_OTHERS=0 CONFIRM_NEWDB=0 ROLLBACK_CONVERT=0 START_HA=1 AUTO_ROLLBACK=0 TRANSFER_MB=16
CMS_PORT=""
ABANDON=()   # rollback: nodes gone for good (the user confirmed): their undo lines are left and listed
is_abandoned() { [[ " ${ABANDON[*]} " == *" $1 "* ]]; }
CONFIRM_FULL=0 SERVICE_HB=yes REPL_SEC=300
CONFIRM_OLDREC=0 DBA_PW_FD=0 DB_ACC_FD=0 OVERWRITE_CHANGED=0 CONFIRM_ABANDON_UNCHECKED=0
DBS_ARG=() NEW_SPEC=() EXIST_SPEC=() KEPT=() NAME_RES=auto NODE_IP_ARG=() HOSTS_ARG=()
# USAGE_ERR: the first argument error. Once the job folder is known nothing exits here: the job refuses it as
# invalid_request after it holds the lock (a rollback or cleanup leaves the job as it was)
USAGE_ERR=""
uerr() { [ -n "$USAGE_ERR" ] || USAGE_ERR=$1; }
# J: what the checks, plan and run take (and what plan and run keep in <job dir>/args); RB: what a rollback takes;
# CMS: the manager's own, taken by every action, once each
J_ARGS=" --master-host --db --new --existing --node-ip --hosts-entry --repl-log-home --backup-path --remote-backup-path --ha-group --ha-port-id --transfer-limit-mb --repl-verify-sec --name-resolution --no-start-ha --no-service-heartbeat --auto-rollback --rollback-convert --confirm-master-restart --confirm-other-db-restart --confirm-new-node-db-restart --confirm-full-restart --confirm-old-records-removal "
RB_ARGS=" --abandon-node --overwrite-changed --confirm-abandon-unchecked "
CMS_ARGS=" --job-dir --ssh-config --node-script-sha256 --cms-port --dba-passwords-fd5 --db-accounts-fd5 "
VAL_ARGS=" --job-dir --ssh-config --node-script-sha256 --cms-port --master-host --db --new --existing --node-ip --hosts-entry --repl-log-home --backup-path --remote-backup-path --ha-group --ha-port-id --transfer-limit-mb --repl-verify-sec --name-resolution --abandon-node "
CMS_SEEN=" "
# take_args <options taken> <1: the manager's own too (the command line), 0: not (the args file)> <arguments...>
take_args() {
  local ok=$1 cms=$2 a v; shift 2
  while [ $# -gt 0 ]; do
    a=$1; shift; v=""
    if [[ $VAL_ARGS == *" $a "* ]]; then
      if [ $# -eq 0 ] || [[ $1 == -* ]]; then uerr "$a needs a value"; continue; fi
      v=$1; shift
    fi
    if [ "$cms" = 1 ] && [[ $CMS_ARGS == *" $a "* ]]; then
      [[ $CMS_SEEN == *" $a "* ]] && { uerr "$a is given twice"; continue; }
      CMS_SEEN+="$a "
    elif [ "$cms" = 1 ] && { [ "$a" = -h ] || [ "$a" = --help ]; }; then
      usage; exit 0
    elif [[ $ok != *" $a "* ]]; then
      if [[ "$J_ARGS$RB_ARGS$CMS_ARGS" == *" $a "* ]]; then uerr "$ACTION does not take $a"; else uerr "unknown argument $a"; fi
      continue
    fi
    case $a in
      --job-dir) JOB_DIR=$v ;;
      --ssh-config) SSH_CONFIG=$v ;;
      --node-script-sha256) NODE_SHA=$v ;;
      --cms-port) CMS_PORT=$v ;;
      --dba-passwords-fd5) DBA_PW_FD=1 ;;
      --db-accounts-fd5) DB_ACC_FD=1 ;;
      --master-host) MASTER_HOST=$v ;;
      --db) DBS_ARG+=("$v") ;;
      --new) NEW_SPEC+=("$v") ;;
      --existing) EXIST_SPEC+=("$v") ;;
      --node-ip) NODE_IP_ARG+=("$v") ;;
      --hosts-entry) HOSTS_ARG+=("$v") ;;
      --repl-log-home) REPL_HOME=$v ;;
      --backup-path) BK_PATH=$v ;;
      --remote-backup-path) RBK_PATH=$v ;;
      --ha-group) HA_GROUP=$v ;;
      --ha-port-id) HA_PORT_ID=$v ;;
      --transfer-limit-mb) TRANSFER_MB=$v ;;
      --repl-verify-sec) REPL_SEC=$v ;;
      --name-resolution) NAME_RES=$v ;;
      --no-start-ha) START_HA=0 ;;
      --no-service-heartbeat) SERVICE_HB=no ;;
      --auto-rollback) AUTO_ROLLBACK=1 ;;
      --rollback-convert) ROLLBACK_CONVERT=1 ;;
      --confirm-master-restart) CONFIRM_RESTART=1 ;;
      --confirm-other-db-restart) CONFIRM_OTHERS=1 ;;
      --confirm-new-node-db-restart) CONFIRM_NEWDB=1 ;;
      --confirm-full-restart) CONFIRM_FULL=1 ;;
      --confirm-old-records-removal) CONFIRM_OLDREC=1 ;;
      --abandon-node) ABANDON+=("$v") ;;
      --overwrite-changed) OVERWRITE_CHANGED=1 ;;
      --confirm-abandon-unchecked) CONFIRM_ABANDON_UNCHECKED=1 ;;
    esac
  done
}
case $ACTION in
  rollback) take_args "$RB_ARGS" 1 "$@" ;;
  cleanup) take_args " " 1 "$@" ;;
  *) take_args "$J_ARGS" 1 "$@" ;;
esac
# PARTIAL: check_server and check_node get only part of the nodes; the checks that need every node (and the new nodes'
# names) are left to check_options, plan and run
PARTIAL=0; case $ACTION in check_server|check_node) PARTIAL=1 ;; esac
# the database passwords: read once into memory (never exported, never in JOB or the log), then the pipe is closed.
# A record of another kind ends the reading (FD5_BAD: the job refuses it as invalid_request)
declare -A DBA_PW=() DB_ACC_USER=() DB_ACC_PW=()
FD5_BAD=""
if [ "$DBA_PW_FD" = 1 ] || [ "$DB_ACC_FD" = 1 ]; then
  while IFS= read -r -d '' _t <&5; do
    case $_t in
      dba) IFS= read -r -d '' _k <&5 && IFS= read -r -d '' _v <&5 || { FD5_BAD="a dba record is cut short"; break; }
           valid_name "$_k" && DBA_PW[$_k]=$_v ;;
      account) IFS= read -r -d '' _k <&5 && IFS= read -r -d '' _u <&5 && IFS= read -r -d '' _v <&5 || { FD5_BAD="an account record is cut short"; break; }
           valid_name "$_k" && { DB_ACC_USER[$_k]=$_u; DB_ACC_PW[$_k]=$_v; } ;;
      *) FD5_BAD="a record of an unknown kind on descriptor 5"; break ;;
    esac
  done
  # the last read ends at the pipe's end: what it got without a NUL is a record cut short
  [ -z "$FD5_BAD" ] && [ -n "$_t" ] && FD5_BAD="a record is cut short on descriptor 5"
  _v=""; _k=""; _u=""; _t=""
  exec 5<&-
fi
# the job (task ha_task): its name in the job file
JOB_KIND=add_nodes
[ -n "$JOB_DIR" ] || { echo "$PROG: --job-dir is required" >&2; exit 2; }
valid_path "$JOB_DIR" || { echo "$PROG: bad --job-dir" >&2; exit 2; }
mkdir -p "$JOB_DIR" || exit 2
# rollback and cleanup: the options of the job they work on (one per line, as the manager kept them)
if [ "$ACTION" = rollback ] || [ "$ACTION" = cleanup ]; then
  if [ -r "$JOB_DIR/args" ]; then
    mapfile -t _sa < "$JOB_DIR/args"
    take_args "$J_ARGS" 0 "${_sa[@]}"
  else
    uerr "the job's options ($JOB_DIR/args) cannot be read"
  fi
fi
[[ $TRANSFER_MB =~ ^[0-9]{1,5}$ ]] || uerr "bad --transfer-limit-mb $TRANSFER_MB"
[[ $REPL_SEC =~ ^[0-9]{1,5}$ ]] && [ "$REPL_SEC" -ge 30 ] || uerr "bad --repl-verify-sec $REPL_SEC (30 or more)"
UUID=$(basename "$JOB_DIR")
TAG="$UUID"
LOG="$JOB_DIR/log"
LOCK="$CUBRID/tmp/ha_add_nodes/lock"
mkdir -p "$(dirname "$LOCK")"

log() { printf '[%s] %s\n' "$(date +%H:%M:%S)" "$*" >> "$LOG"; }

# ------------------------------------------------ job and step state files (read by the manager)

# U15: a reserve the job gives up when a state file cannot be written (its folder's disk is full), so that state, and
# the end, can still be written; the run stops at the next step (state_write_failed)
RESERVE="$JOB_DIR/reserve" STATE_WRITE_FAILED=0 RESERVE_MADE=0
head -c 1048576 /dev/zero > "$RESERVE" 2>/dev/null && RESERVE_MADE=1 || rm -f "$RESERVE"
# state_failed: a state write failed, here or in a subshell (it let the reserve go)
state_failed() { [ "$STATE_WRITE_FAILED" = 1 ] || { [ "$RESERVE_MADE" = 1 ] && [ ! -e "$RESERVE" ]; }; }
# job_dir_ok: the job folder has 1 MB free (as much as the reserve; a few KB that a removed file freed are not room)
# and 4 KB can be written there now
job_dir_ok() {
  local r=0 kb
  kb=$(df -Pk "$JOB_DIR" 2>/dev/null | awk 'NR == 2 { print $4 }')
  [[ $kb =~ ^[0-9]+$ ]] && [ "$kb" -lt 1024 ] && return 1
  { printf '%4096s' x > "$JOB_DIR/wtest"; } 2>/dev/null || r=1
  rm -f "$JOB_DIR/wtest"
  return $r
}
state_full() {
  [ "$STATE_WRITE_FAILED" = 1 ] && return 0
  STATE_WRITE_FAILED=1; rm -f "$RESERVE"
  log "a state file of the job could not be written: the disk of $JOB_DIR is full or read-only (the reserve was let go)"
}
# jd_full: the job folder cannot take the job's state or the nodes' answers any more (U15). A wait without a time limit
# stops on it (it would ask on and never read an answer), and so does the run before its next step
jd_full() { state_failed || ! job_dir_ok; }
# job_tmp <name>: a temporary file of the job, in its folder; in $TMPDIR (/tmp) when that folder cannot be written, so
# the calls that end the job can still read their answers
job_tmp() { if job_dir_ok; then mktemp "$JOB_DIR/$1.XXXXXX"; else mktemp "${TMPDIR:-/tmp}/ha_task.$UUID.$1.XXXXXX"; fi; }
# JD_LOST: a node's answer was lost because the job folder could not take it (on_node); the checks end with
# job_dir_no_room then
JD_LOST=0
declare -A JOB=()
job_write() {   # swapped in only when the whole file was written (a full disk keeps the last good state)
  local k tmp="$JOB_DIR/job.tmp" ok try
  for try in 1 2; do
    ok=1
    : > "$tmp" 2>/dev/null || ok=0
    if [ $ok = 1 ]; then
      for k in "${!JOB[@]}"; do printf '%s=%s\n' "$k" "$(one_line "${JOB[$k]}")" >> "$tmp" 2>/dev/null || { ok=0; break; }; done
    fi
    [ $ok = 1 ] && mv -f "$tmp" "$JOB_DIR/job" 2>/dev/null && { status_json_write "$JOB_DIR"; return 0; }
    rm -f "$tmp"
    [ "$try" = 1 ] && state_full
  done
  # a folder made read-only still lets the existing file be written over: the state goes there directly (not on a full
  # disk, where a half-written file would replace the last good state)
  if [ ! -w "$JOB_DIR" ] && [ -w "$JOB_DIR/job" ]; then
    { for k in "${!JOB[@]}"; do printf '%s=%s\n' "$k" "$(one_line "${JOB[$k]}")"; done; } > "$JOB_DIR/job" 2>/dev/null && { status_json_write "$JOB_DIR"; return 0; }
  fi
  return 1
}
job_set() { JOB[$1]=$2; job_write; }

S_ID=() S_TITLE=() S_NODE=() S_DB=() S_STATE=() S_DETAIL=() S_STAGE=()
steps_write() {
  local i tmp="$JOB_DIR/steps.tmp" ok try
  for try in 1 2; do
    ok=1
    : > "$tmp" 2>/dev/null || ok=0
    if [ $ok = 1 ]; then
      for i in "${!S_ID[@]}"; do
        printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$((i + 1))" "${S_ID[$i]}" "${S_TITLE[$i]}" "${S_NODE[$i]}" "${S_DB[$i]}" \
          "${S_STATE[$i]}" "$(one_line "${S_DETAIL[$i]}")" "${S_STAGE[$i]:-}" >> "$tmp" 2>/dev/null || { ok=0; break; }
      done
    fi
    [ $ok = 1 ] && mv -f "$tmp" "$JOB_DIR/steps" 2>/dev/null && { status_json_write "$JOB_DIR"; return 0; }
    rm -f "$tmp"
    [ "$try" = 1 ] && state_full
  done
  if [ ! -w "$JOB_DIR" ] && [ -w "$JOB_DIR/steps" ]; then
    { for i in "${!S_ID[@]}"; do
        printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$((i + 1))" "${S_ID[$i]}" "${S_TITLE[$i]}" "${S_NODE[$i]}" "${S_DB[$i]}" \
          "${S_STATE[$i]}" "$(one_line "${S_DETAIL[$i]}")" "${S_STAGE[$i]:-}"
      done; } > "$JOB_DIR/steps" 2>/dev/null && { status_json_write "$JOB_DIR"; return 0; }
  fi
  return 1
}
step_add() { S_STAGE+=("$1"); S_ID+=("$2"); S_TITLE+=("$3"); S_NODE+=("$4"); S_DB+=("$5"); S_STATE+=(pending); S_DETAIL+=(""); }
# the step table is the one record of where a run or plan is (a job killed in it says so from there, as status shows it)
step_set() { S_STATE[$1]=$2; [ $# -ge 3 ] && S_DETAIL[$1]=$3; steps_write; }

# ------------------------------------------------ lock: content-based, flock only while the file is changed

lock_edit() {   # lock_edit <function>: runs the function with the lock file content in $LOCKED, under flock
  local rc
  exec {lfd}>>"$LOCK"
  flock -x "$lfd"
  LOCKED=$(cat "$LOCK" 2>/dev/null)
  "$1"
  rc=$?
  exec {lfd}>&-
  return $rc
}
lock_in_use() {   # 0 when another job holds the lock: its script runs, or the manager reserved it for it under a minute ago
  # (a script that ended or died holds nothing; this job's own reservation is taken over)
  local w u p t
  read -r w u p t <<< "$LOCKED"
  case $w in
    running) [ -n "$t" ] && [ "$(proc_start "$p")" = "$t" ] ;;
    starting) [ "$u" != "$UUID" ] && [ $(( $(epoch) - p )) -lt 60 ] ;;
    *) return 1 ;;
  esac
}
lock_take_fn() {
  if lock_in_use; then return 1; fi
  printf 'running %s %s %s\n' "$UUID" "$$" "$(proc_start $$)" > "$LOCK"
}
lock_free_fn() { case $LOCKED in "running $UUID "*) : > "$LOCK" ;; esac; }

# ------------------------------------------------ agent and remote execution

declare -A NODE_LOCAL=() NODE_INFO=() N_CUBRID=()
OUT="" RC=0 ANSWERED_N=0 LAST_NOT_SENT=0 LAST_ACTION="" LAST_ARGS="" TIMED_OUT=0 CANCEL_KILLED=0 NO_RESULT=0 MAY_HAVE_RUN=0 CONN_LOST=0 UNDO_FAILED=0 UNSENT_NO_ANSWER=0
# Each command runs in the background so a cancel is noticed at once. interruptible: on cancel the client is
# stopped (the agent then drops the transfer); otherwise the command is waited for, up to its limit.
proc_alive() { local st; st=$(cat "/proc/$1/stat" 2>/dev/null) || return 1; st=${st##*) }; [ "${st%% *}" != Z ]; }
run_bg() {   # run_bg <limit seconds> <interruptible 0|1> <command...> ; sets OUT, RC
  local limit=$1 intr=$2 pid t0 tmp noted=0
  shift 2
  TIMED_OUT=0 CANCEL_KILLED=0
  # nothing changes once the undo log cannot be written (I4)
  if [ "$UNDO_FAILED" = 1 ] && [ "$IN_ROLLBACK" = 0 ]; then OUT="the undo log cannot be written"; RC=1; return 1; fi
  tmp=$(job_tmp out)
  # an asynchronous command gets /dev/null as stdin unless it is given one explicitly
  "$@" < "${RUN_IN:-/dev/null}" > "$tmp" 2>&1 &
  pid=$!
  t0=$(epoch)
  while proc_alive "$pid"; do
    if [ "$CANCEL" = 1 ] && [ "$IN_ROLLBACK" = 0 ]; then
      if [ "$intr" = 1 ]; then
        kill "$pid" 2>/dev/null
        wait "$pid" 2>/dev/null
        OUT=$(cat "$tmp"); rm -f "$tmp"; RC=130; CANCEL_KILLED=1
        return 130
      fi
      if [ $noted = 0 ]; then
        noted=1
        job_set detail "cancel pending: waiting for $(one_line "$*" | cut -c1-150)"
      fi
    fi
    if [ $(( $(epoch) - t0 )) -gt "$limit" ]; then
      # KILL: during the rollback TERM is ignored, and an ignored signal stays ignored in the commands it starts
      kill -KILL "$pid" 2>/dev/null
      wait "$pid" 2>/dev/null
      OUT=$(cat "$tmp"); rm -f "$tmp"; RC=124; TIMED_OUT=1
      return 124
    fi
    sleep 0.2
  done
  wait "$pid"
  RC=$?
  # a trapped signal (the cancel's TERM) ends wait early with 128+n while the command's own status is still to come:
  # wait again for the command itself (not killed: TERM went to this shell only)
  local r
  while [ "$RC" -gt 128 ]; do
    wait "$pid" 2>/dev/null; r=$?
    [ "$r" = 127 ] && break   # no such child any more: RC stays
    RC=$r
    [ "$RC" -gt 128 ] && ! kill -0 "$pid" 2>/dev/null && break
  done
  OUT=$(cat "$tmp")
  rm -f "$tmp"
  return $RC
}

# ssh60 <host> <remote command>: timeout 60 ssh with the output through a file, printed after it ends. A command that
# goes through the shared connection (ControlMaster) hands it its stdout: a $(...) on ssh itself waits until the shared
# connection dies (about 3 minutes on a node that went silent), not the 60 s (AUDITOR 8-1). stdin is the caller's
ssh60() {
  local f rc
  f=$(mktemp) || { echo "cannot make a temporary file"; return 125; }
  timeout 60 ssh -F "$SSH_CONFIG" -T "$1" "$2" > "$f" 2>&1; rc=$?
  cat "$f"; rm -f "$f"
  return $rc
}
ssh_alive() { timeout 10 ssh -F "$SSH_CONFIG" -O check "$1" </dev/null >/dev/null 2>&1; }

# the node's $CUBRID, read through its login shell (bash: .bash_profile, csh/tcsh: .cshrc); the command line stays
# fixed ("sh -s"), the small reader comes on stdin
discover_cubrid() {   # discover_cubrid <host> : sets N_CUBRID[host]; OUT has the reason when it fails (DISC_RC: 124 no answer, 255 ssh)
  local out
  DISC_RC=0
  out=$(ssh60 "$1" 'sh -s' <<'READ'
s=$(getent passwd "$(id -un)" | cut -d: -f7)
case $s in
  */csh|*/tcsh) v=$("$s" -c 'echo "$CUBRID"' </dev/null 2>/dev/null) ;;
  *) v=$(bash -l -c 'echo "$CUBRID"' </dev/null 2>/dev/null) ;;
esac
echo "@@CUBRID=$v"
READ
)
  local v rc=$?
  # M28: no answer in time and a failed ssh are said as such, not as "CUBRID not found"
  if [ $rc -eq 124 ]; then DISC_RC=124 OUT="no answer from $1 in 60 s"; return 1; fi
  if [ $rc -eq 255 ]; then DISC_RC=255 OUT="ssh to $1 failed: $(printf '%s\n' "$out" | grep -v '^$' | tail -1)"; return 1; fi
  v=$(printf '%s\n' "$out" | sed -n 's/^@@CUBRID=//p' | tail -1)
  if [ -z "$v" ] || ! valid_path "$v"; then OUT=${v:-$(printf '%s\n' "$out" | grep -v '^$' | tail -1)}; return 1; fi
  N_CUBRID[$1]=$v
}

# A call of the node script: on stdin a line with the number of arguments, then each argument ended by a NUL
# ("--job" <uuid> <action> <args...>); for recv the file follows (FEED_DATA from byte FEED_FROM).
FEED_DATA="" FEED_FROM=0
# throttle <bytes per second>: stdin to stdout, at most that many bytes in each second (no extra tools: dd reads
# up to a second's worth, then the rest of the second is slept away)
throttle() {
  local per=$1 bs=65536 cnt t0 ms bytes
  cnt=$(( (per + bs - 1) / bs ))
  while :; do
    t0=$(date +%s%N)
    { bytes=$(LC_ALL=C dd bs=$bs count=$cnt iflag=fullblock 2>&1 >&3 | sed -n 's/^\([0-9]*\) bytes.*/\1/p'); } 3>&1
    # the end of the data (a short read): no wait after the last part
    [ "${bytes:-0}" -lt $(( cnt * bs )) ] && return 0
    ms=$(( ($(date +%s%N) - t0) / 1000000 ))
    [ $ms -lt 1000 ] && sleep "0.$(printf '%03d' $(( 1000 - ms )))"
  done
}
write_call() {   # write_call <file> <action> [args...]
  local f=$1
  shift
  { printf '%s\n' "$(( $# + 2 ))"; printf '%s\0' --job "$UUID" "$@"; } > "$f"
}
kill_tree() {   # kill_tree <pid> : the process and its children (a pipeline started in the background)
  local c
  for c in $(awk -v p="$1" '{ s=$0; sub(/.*\) /, "", s); split(s, f, " "); if (f[2] == p) { n=split(FILENAME, q, "/"); print q[3] } }' /proc/[0-9]*/stat 2>/dev/null); do
    kill_tree "$c"
  done
  kill -KILL "$1" 2>/dev/null
}

# on_node <host> <limit> <interruptible> <action> [args...] : the node action's output in OUT, status in RC.
# Flags for the caller: TIMED_OUT / CANCEL_KILLED (from run_bg), NO_RESULT (no @@END line), CONN_LOST (the host's
# connection is gone), MAY_HAVE_RUN (no result although the command may have started).
on_node() {
  local host=$1 limit=$2 intr=$3 call feeder="" fifo="" not_sent="" undo_n
  undo_n=$(grep -c '^U' "$UNDO" 2>/dev/null); undo_n=${undo_n:-0}
  LAST_NOT_SENT=0
  shift 3
  LAST_ACTION="$host $1" LAST_ARGS="${*:2}"
  log "$host: $*"
  NO_RESULT=0 MAY_HAVE_RUN=0 CONN_LOST=0 UNSENT_NO_ANSWER=0
  call=$(job_tmp call)
  write_call "$call" "$@" 2>/dev/null || not_sent="the call could not be written: the job's folder $JOB_DIR cannot be written (its disk is full or read-only)"
  # the command in flight: a rollback of a job that was killed reads it (it may still run on the node)
  printf '%s\n' "$host $*" > "$JOB_DIR/inflight"
  local in=$call
  if [ -n "$FEED_DATA" ] && [ -z "$not_sent" ]; then
    # the call and then the data, through a FIFO so ssh (or bash) stays the direct child that run_bg stops
    fifo="$call.fifo"; mkfifo -m 600 "$fifo"
    if [ "$TRANSFER_MB" -gt 0 ]; then
      { cat "$call"; tail -c +$(( FEED_FROM + 1 )) "$FEED_DATA" | throttle $(( TRANSFER_MB * 1048576 )); } > "$fifo" 2>/dev/null &
    else
      { cat "$call"; tail -c +$(( FEED_FROM + 1 )) "$FEED_DATA"; } > "$fifo" 2>/dev/null &
    fi
    feeder=$!
    in=$fifo
  fi
  if [ -n "$not_sent" ]; then
    RC=1; TIMED_OUT=0; CANCEL_KILLED=0; JD_LOST=1
  elif [ "$UNDO_FAILED" = 1 ] && [ "$IN_ROLLBACK" = 0 ]; then
    RC=1; TIMED_OUT=0; CANCEL_KILLED=0; not_sent="the undo log cannot be written, so nothing more is changed (the list of changes may be incomplete)"
  elif [ "${NODE_LOCAL[$host]:-0}" = 1 ]; then
    RUN_IN=$in run_bg "$limit" "$intr" bash "$NODE_SCRIPT_L" --node
  elif [ -z "${N_CUBRID[$host]:-}" ] && ! discover_cubrid "$host"; then
    RC=255; TIMED_OUT=0; CANCEL_KILLED=0; not_sent="cannot find CUBRID there: $OUT"
    # no answer while CUBRID was looked up there: the command itself was not sent (not TIMED_OUT, which means a
    # command that may still run; UNSENT_NO_ANSWER keeps the "no answer" cause)
    [ "${DISC_RC:-0}" = 124 ] && { UNSENT_NO_ANSWER=1; not_sent="$OUT"; }
    [ "${DISC_RC:-0}" = 255 ] && not_sent="$OUT"
  elif ! ssh_alive "$host"; then
    RC=255; TIMED_OUT=0; CANCEL_KILLED=0; not_sent="the connection to $host is gone"
  else
    RUN_IN=$in run_bg "$limit" "$intr" ssh -F "$SSH_CONFIG" -T "$host" "${N_CUBRID[$host]}/share/scripts/ha/ha_task.sh --node"
  fi
  if [ -n "$feeder" ]; then kill_tree "$feeder"; wait "$feeder" 2>/dev/null; fi
  rm -f "$call" "$fifo" "$JOB_DIR/inflight"
  FEED_DATA="" FEED_FROM=0
  if [ -n "$not_sent" ]; then
    # nothing was sent: the command did not start there
    NO_RESULT=1 MAY_HAVE_RUN=0 LAST_NOT_SENT=1
    [ "${NODE_LOCAL[$host]:-0}" = 1 ] || ssh_alive "$host" || CONN_LOST=1
    OUT="$not_sent (the command was not started)"
    printf '  %s\n' "$OUT" >> "$LOG"
    return 255
  fi
  local full=$OUT body
  body=$(printf '%s\n' "$full" | awk '/^@@BEGIN$/ { on=1; next } /^@@END / { on=0; next } on')
  printf '%s\n' "$full" | sed 's/^/  /' >> "$LOG"
  # M28: a call that ran out of time says so first (the output so far follows)
  # the note on a line of its own: callers read the output lines by their first word (keep_old: MOVED, PARENT, CREATED)
  if [ "$TIMED_OUT" = 1 ]; then OUT="no answer from $host in $limit s${body:+$'\n'$body}"; return $RC; fi
  if [ "$CANCEL_KILLED" = 1 ]; then OUT=$body; return $RC; fi
  if ! printf '%s\n' "$full" | grep -q '^@@END '; then
    NO_RESULT=1
    # the last meaningful line (not the markers of the node script)
    OUT=$(printf '%s\n' "$full" | grep -v '^[[:space:]]*$' | grep -v '^@@' | tail -1)
    [ -n "$OUT" ] || OUT="no result from $host"
    if ! job_dir_ok; then
      # U15: the answer had nowhere to go (its file is in the job folder, and that disk is full or read-only); the
      # command may have run there
      MAY_HAVE_RUN=1 JD_LOST=1; OUT="the answer from $host was lost (the job's folder cannot be written)"
    elif [ "${NODE_LOCAL[$host]:-0}" = 1 ]; then MAY_HAVE_RUN=1
    elif ! ssh_alive "$host"; then
      # 255 and no result and the master is gone: the connection broke (the command may have started)
      CONN_LOST=1; MAY_HAVE_RUN=1; OUT="the connection to $host broke: $OUT"
    else
      # some other ssh failure (a session refused, ...): the command may still have started
      MAY_HAVE_RUN=1; OUT="ssh to $host failed: $OUT"
    fi
    [ "$RC" -eq 0 ] && RC=255
    return "$RC"
  fi
  OUT=$body
  # an answer came: every change recorded before this call is known to have been done or tried
  ANSWERED_N=$undo_n
  RC=$(printf '%s\n' "$full" | sed -n 's/^@@END \([0-9]*\).*/\1/p' | tail -1)
  return "${RC:-1}"
}

# send_file <host> <local file> <remote file> : through the node's recv (size and sha256 compared there). U11: one
# try's time limit follows the file's size (three times its time at the transfer limit, 16 MB/s without one; at least
# 6 hours). A try that broke off or ran out of time goes on from what arrived (--append) while the connection is there
# and the tries get further; three tries in a row without progress (or 10 in all) fail
send_file() {
  local h=$1 f=$2 dst=$3 size sum off=0 last=0 stuck=0 tries=0 mode=() lim rate a to why
  size=$(wc -c < "$f" | tr -d ' '); sum=$(sha256sum "$f" | cut -d' ' -f1)
  rate=$(( TRANSFER_MB > 0 ? TRANSFER_MB * 1048576 : 16777216 ))
  lim=$(( size / rate * 3 )); [ "$lim" -ge 21600 ] || lim=21600
  while :; do
    FEED_DATA=$f FEED_FROM=$off
    on_node "$h" "$lim" 1 recv "$dst" "$size" "$sum" "${mode[@]}" && return 0
    [ "$CANCEL_KILLED" = 1 ] && return 130
    [ "$CONN_LOST" = 1 ] && return 1
    # the try's own reason (size or sha256 different, a write that failed, no answer): the message ends with it
    tries=$((tries + 1)) to=$TIMED_OUT why=$(call_why)
    # what arrived, read twice: a receiver whose input was cut ends at once; one that still writes is not added to
    sleep 1
    on_node "$h" 60 0 recv_size "$dst" || { OUT="$why; then the size check failed: $(call_why)"; return 1; }
    a=$(printf '%s\n' "$OUT" | sed -n 's/^SIZE //p'); a=${a:-0}
    sleep 2
    on_node "$h" 60 0 recv_size "$dst" || { OUT="$why; then the size check failed: $(call_why)"; return 1; }
    off=$(printf '%s\n' "$OUT" | sed -n 's/^SIZE //p'); off=${off:-0}
    [ "$a" = "$off" ] || { OUT="the receiver on $h still writes after its try ended"; return 1; }
    if [ "$off" -gt "$last" ] && [ "$off" -lt "$size" ]; then stuck=0 last=$off
    else stuck=$((stuck + 1))
    fi
    if [ "$off" -gt 0 ] && [ "$off" -lt "$size" ]; then mode=(--append); else off=0 last=0 mode=(); fi
    [ "$stuck" -lt 3 ] && [ "$tries" -lt 10 ] || { OUT="$why (try $tries, $off of $size bytes there)"; return 1; }
    log "$h: transfer of $f continues from byte $off (the last try $([ "$to" = 1 ] && echo "ran out of its $lim s" || echo "broke off"))"
  done
}

kv() { printf '%s\n' "$1" | sed -n "s/^$2=//p" | head -1; }
# mode_is <mode output> <db> <state>: the line "<db> <state>" of the node's mode answer, exactly (M05: "log active" is
# not "applog active")
mode_is() { printf '%s\n' "$1" | grep -qxF "$2 $3"; }

# ------------------------------------------------ undo log

UNDO="$JOB_DIR/undo"
undo_add() {   # undo_add <step no> <host> <kind> [args...] (no tabs in values)
  local n
  n=$(grep -c '^U' "$UNDO" 2>/dev/null); n=$(( ${n:-0} + 1 ))
  local IFS=$'\t'
  if ! printf 'U\t%s\t%s\t%s\t%s\n' "$n" "$1" "$2" "${*:3}" >> "$UNDO"; then
    UNDO_FAILED=1
    return 1
  fi
}

# ------------------------------------------------ failure and cancel

FAIL_CODE="" FAIL_MSG=""
fail() { FAIL_CODE=$1; FAIL_MSG=$2; return 1; }
# call_why: why the last on_node call gave no usable answer (its output, or the time limit that ended it)
call_why() { if [ "$TIMED_OUT" = 1 ]; then printf 'no answer in time'; else one_line "$OUT" | cut -c1-200; fi; }

# ---- D21 (12-22): the waits for an HA start or a database boot have no time limit; the job shows what it waits for
# (waiting_for, waiting_node, waiting_since; boot_state, recovery_percent, recovery_phase of the databases booting) and
# a cancel ends them. Each look at the node is a short call: one without an answer only means "unknown this time".
START_N=0
# cancel_now: a cancel to act on: of the run (CANCEL) outside the rollback, of the rollback (RB_CANCEL) in it
# (CANCEL_ACTED: a cancel was acted on, so a rollback tells an undo ended by its cancel from one that failed)
CANCEL_ACTED=0
cancel_now() { { { [ "$CANCEL" = 1 ] && [ "$IN_ROLLBACK" = 0 ]; } || { [ "$RB_CANCEL" = 1 ] && [ "$IN_ROLLBACK" = 1 ]; }; } && CANCEL_ACTED=1; }
rb_trap() { trap 'RB_CANCEL=1; log "cancel requested: the rollback stops before its next undo (a start it waits for ends now)"' TERM INT; }
# wait_gone <host>: M-03 (12-22, option B): 0 when the job's connection to <host> is gone, which ends a wait on that
# node (connection_lost): the job cannot log in again (the passwords are used once and not kept), so it would never
# see the node come back (a reboot). A node that only answers late is not gone. The one place to change this
# (return 1: such a wait goes on until a cancel)
wait_gone() { [ "${NODE_LOCAL[$1]:-0}" = 1 ] && return 1; ssh_alive "$1" && return 1; return 0; }
# gone_flags <host> <action>: the flags of a lost connection under a start that may still run there (the step's end
# is then connection_lost and nothing is undone on top of it: rollback_blocked)
gone_flags() { NO_RESULT=1 MAY_HAVE_RUN=1 CONN_LOST=1 TIMED_OUT=0 UNSENT_NO_ANSWER=0 LAST_NOT_SENT=0 LAST_ACTION="$1 $2" LAST_ARGS=""; }
wait_set() {   # <waiting_for> <node>
  JOB[waiting_for]=$1 JOB[waiting_node]=$2 JOB[waiting_since]=$(epoch) JOB[boot_state]="" JOB[recovery_percent]="" JOB[recovery_phase]=""
  job_write
}
wait_clear() {
  [ -n "${JOB[waiting_for]:-}" ] || return 0
  JOB[waiting_for]="" JOB[waiting_node]="" JOB[waiting_since]="" JOB[boot_state]="" JOB[recovery_percent]="" JOB[recovery_phase]=""
  job_write
}
# wait_boot <host> <db>...: how the databases boot there (boot_progress): the first one not yet registered, else
# registered; unknown when the call got no answer. Written only when it changed
wait_boot() {
  local h=$1 line st p="" ph=""
  shift
  [ $# -gt 0 ] || return 0
  if on_node "$h" 60 0 boot_progress "$@"; then
    line=$(printf '%s\n' "$OUT" | awk '$1 == "BOOT" && $3 != "registered" { print; exit }')
    [ -n "$line" ] || line=$(printf '%s\n' "$OUT" | awk '$1 == "BOOT" { print; exit }')
    read -r _ _ st p ph <<< "$line"
  else st=unknown
  fi
  if [ "${st:-unknown}" != "${JOB[boot_state]:-}" ] || [ "$p" != "${JOB[recovery_percent]:-}" ]; then
    JOB[boot_state]=${st:-unknown} JOB[recovery_percent]=$p JOB[recovery_phase]=$ph; job_write
  fi
}
# start_kill <host> <tag> [<db>...]: a cancelled start: its processes there end (bg_kill); what left them (cub_master,
# servers of <db>) may go on booting: JOB[left_starting] ("<host>:<program>:<pid>[:<db>];..."), stopped by the next stop
# BG_PENDING[<host>]=<tag>: background heartbeat starts of the full restart (full_start_master, full_start_new) that were
# sent and whose end was not read yet; a cancel between steps ends them (bg_pending_kill), so none runs unwatched
declare -A BG_PENDING=()
# lost_add <host> <"host action args">: a node where a command may still run (or that cannot be looked at): a rollback
# checks it first (lost_nodes, lost_actions); added to what is there
lost_add() {
  [[ " ${JOB[lost_nodes]:-} " == *" $1 "* ]] || JOB[lost_nodes]+="${JOB[lost_nodes]:+ }$1"
  # the entries are ";"-separated: compared whole (db-node2 is not node2)
  [[ ";${JOB[lost_actions]:-}" == *";$2;"* ]] || JOB[lost_actions]+="$2;"
}
# the last call as "<host> <action>[ <args>]" and "<action>[ <args>]" (no space after an action without arguments)
last_call() { printf '%s' "${LAST_ACTION}${LAST_ARGS:+ $LAST_ARGS}"; }
last_cmd() { printf '%s' "${LAST_ACTION#* }${LAST_ARGS:+ $LAST_ARGS}"; }
bg_pending_kill() {   # the flags of the call that stopped the job are kept (the report reads them after); BGK_NOTE
  local h t i ms_done=0 sv=("$OUT" "$RC" "$TIMED_OUT" "$CANCEL_KILLED" "$NO_RESULT" "$MAY_HAVE_RUN" "$CONN_LOST" "$UNSENT_NO_ANSWER" "$LAST_NOT_SENT" "$LAST_ACTION" "$LAST_ARGS")
  BGK_NOTE=""
  # after undo_write_failed no call is sent any more (on_node); reading an end and ending a start change nothing the
  # rollback would undo, so they are sent here
  local uf=$UNDO_FAILED; UNDO_FAILED=0
  # the old master's servers were seen running (full_master_server) or it became active (full_wait_master)
  for i in "${!S_ID[@]}"; do case ${S_ID[$i]} in full_master_server|full_wait_master) [ "${S_STATE[$i]}" = done ] && ms_done=1 ;; esac; done
  for h in "${!BG_PENDING[@]}"; do
    t=${BG_PENDING[$h]}
    # then its start only waits its last seconds and its processes are those servers; it is left to end (the next stop
    # of that node stops what it started)
    if [ "$h" = "$MASTER_HOST" ] && [ "$ms_done" = 1 ]; then
      unset "BG_PENDING[$h]"; log "$h: its cubrid heartbeat start is left to end (its servers run)"
      BGK_NOTE+="${BGK_NOTE:+, }$h left to end (its servers run)"; continue
    fi
    # an end already there is only read (nothing is ended); only a start that still runs, or no answer, is ended
    on_node "$h" 60 0 ha_start_result "$t"
    # no files there: its start call got no answer and had not started it (yet; it may still start), or its end was
    # read already (reading it removes them) and that answer got lost. Nothing is ended
    if [ "$OUT" = NOT_STARTED ]; then
      unset "BG_PENDING[$h]"; log "$h: its cubrid heartbeat start left no files there (not started, or its end was read already)"
      BGK_NOTE+="${BGK_NOTE:+, }$h left no start files (not started, or its end was read already)"; continue
    fi
    if printf '%s\n' "$OUT" | grep -q '^RC [0-9]*$'; then
      unset "BG_PENDING[$h]"; log "$h: its cubrid heartbeat start had ended ($(printf '%s\n' "$OUT" | grep '^RC ' | tail -1))"
      BGK_NOTE+="${BGK_NOTE:+, }$h had ended"; continue
    fi
    start_kill "$h" "hb.$t" "${D[@]}"
    if [ "$KILL_FAILED" = 1 ]; then BGK_NOTE+="${BGK_NOTE:+, }$h could not be ended (it may still run there)"
    else BGK_NOTE+="${BGK_NOTE:+, }$h ended"
    fi
  done
  UNDO_FAILED=$uf
  OUT=${sv[0]} RC=${sv[1]} TIMED_OUT=${sv[2]} CANCEL_KILLED=${sv[3]} NO_RESULT=${sv[4]} MAY_HAVE_RUN=${sv[5]} CONN_LOST=${sv[6]} UNSENT_NO_ANSWER=${sv[7]} LAST_NOT_SENT=${sv[8]} LAST_ACTION=${sv[9]} LAST_ARGS=${sv[10]}
}
start_kill() {   # KILL_FAILED=1 when the call that ends it got no answer
  local h=$1 tag=$2 x
  shift 2
  KILL_FAILED=0
  [ "hb.${BG_PENDING[$h]:-}" = "$tag" ] && unset "BG_PENDING[$h]"
  if on_node "$h" 60 0 bg_kill "$tag" "$@"; then
    while read -r _ x; do
      [ -n "$x" ] && JOB[left_starting]+="${JOB[left_starting]:+;}$h:${x// /:}"
    done < <(printf '%s\n' "$OUT" | grep '^LEFT ')
    # the old master's start ended with nothing of it left running: HA does not run there, the group is stopped
    # there as well (group_down_note no longer says it may run there)
    [ "$h" = "$MASTER_HOST" ] && ! printf '%s\n' "$OUT" | grep -q '^LEFT ' && JOB[master_start_at]=""
    job_write
    log "$h: the cancelled start was ended${JOB[left_starting]:+; left running: ${JOB[left_starting]}}"
  else
    log "$h: the cancelled start could not be ended ($(call_why)): it may still run there"
    JOB[left_starting]+="${JOB[left_starting]:+;}$h:unknown"
    KILL_FAILED=1
    # as for a lost connection: a rollback first checks there that no start or stop still runs (node_quiet: busy
    # ha_start_bg, any "cubrid ... start|stop" of this account), and is blocked when it cannot tell
    lost_add "$h" "$h ha_start_bg $tag"
    job_write
  fi
}
# start_cmd <host> <dbs, comma separated or empty> <action> [args...]: a start action of the node script (ha_start,
# server_start, server_ensure, up_rest) run in the background there and waited for without a time limit
# (waiting_for start_command; the boot of <dbs> is shown). Its end: the command's own (output in OUT, status in RC),
# a cancel (its processes there are ended: start_kill; RC 130, CANCEL_KILLED=1), or the connection gone (wait_gone:
# RC 255, the flags of a lost connection)
start_cmd() {
  local h=$1 dbs=() what=$3 tag out
  IFS=, read -ra dbs <<< "$2"
  shift 2
  START_N=$(( START_N + 1 )); tag="$TAG.$(( 100000 + START_N ))"
  on_node "$h" 60 0 bg_run "$tag" "$@" || return $RC
  wait_set start_command "$h"
  while :; do
    if cancel_now; then
      start_kill "$h" "$tag" "${dbs[@]}"
      wait_clear; OUT="cancelled while $what ran on $h"; RC=130; CANCEL_KILLED=1; LAST_ACTION="$h $what"; LAST_ARGS="${*:2}"
      return 130
    fi
    # the job folder full (U15): the wait stops (state_write_failed); the start may still run there (lost_nodes)
    if jd_full; then
      wait_clear; NO_RESULT=1 MAY_HAVE_RUN=1 TIMED_OUT=0 CONN_LOST=0 UNSENT_NO_ANSWER=0 LAST_NOT_SENT=0 LAST_ACTION="$h $what" LAST_ARGS="${*:2}"
      OUT="the wait for $what on $h stopped (it may still run there)"; RC=1; return 1
    fi
    on_node "$h" 60 0 bg_result "$tag"; out=$OUT
    if [ "$out" = RUNNING ]; then wait_boot "$h" "${dbs[@]}"; sleep 2; continue; fi
    if printf '%s\n' "$out" | grep -q '^RC [0-9]*$'; then
      wait_clear
      RC=$(printf '%s\n' "$out" | sed -n 's/^RC \([0-9]*\)$/\1/p' | tail -1); OUT=$(printf '%s\n' "$out" | grep -v '^RC [0-9]*$')
      LAST_ACTION="$h $what" LAST_ARGS="${*:2}"
      return "${RC:-1}"
    fi
    if [ "$out" = NOT_STARTED ]; then
      wait_clear; OUT="the end of $what on $h cannot be read: its files there are gone"; RC=1; return 1
    fi
    # no answer this time: the wait ends only when the connection is gone
    if wait_gone "$h"; then
      wait_clear; gone_flags "$h" "$what"; LAST_ARGS="${*:2}"; OUT="the connection to $h broke while $what ran there (the job cannot log in again)"; RC=255
      return 255
    fi
    sleep 2
  done
}
# A command that did not answer in time: the long ones and the ones that start or stop CUBRID processes may still
# be running on the node, so nothing is undone on top of them (rollback_blocked). The others (file and folder
# edits, reads) finish at once on the node: no answer means the connection is gone, and the job rolls back.
may_still_run() {
  case $1 in
    restore|first_copylog|backup|bg_run|ha_start|ha_stop|server_start|server_ensure|server_stop|server_stop_ensure|master_down|master_start|reload|reload_ensure|repl|repl_stop_ensure|down|ha_start_bg|up_rest) return 0 ;;
  esac
  return 1
}
# a cancel after the run's steps ended (RUN_DONE: it fails and the automatic rollback is coming) is the cancel of that
# rollback (the job file still says phase run until it starts)
RUN_DONE=0
trap 'if [ "$RUN_DONE" = 1 ]; then RB_CANCEL=1; log "cancel requested: the automatic rollback stops before its first undo"; else CANCEL=1; log "cancel requested"; fi' TERM INT
# a rollback by request takes a cancel as a cancel of the rollback from its start
[ "$ACTION" = rollback ] && rb_trap

# ------------------------------------------------ inputs

NEW_HOST=() NEW_ROLE=() NEW_PORT=()
EX_HOST=() EX_PORT=() EX_ROLE=()
declare -A GIVEN_IP=()
EXTRA_NAMES=()   # --hosts-entry names: in the table even when no node looks them up
ipv4_ok() { [[ $1 =~ ^([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})\.([0-9]{1,3})$ ]] && [ "${BASH_REMATCH[1]}" -le 255 ] && [ "${BASH_REMATCH[2]}" -le 255 ] && [ "${BASH_REMATCH[3]}" -le 255 ] && [ "${BASH_REMATCH[4]}" -le 255 ]; }
parse_inputs() {
  local s r h p u x
  for s in "${NEW_SPEC[@]}"; do
    IFS=: read -r r h p u x <<< "$s"
    [ -z "$x" ] || { fail invalid_request "bad --new $s (<slave|replica>:<host>:<port>:<user>)"; return 1; }
    [ "$r" = slave ] || [ "$r" = replica ] || { fail invalid_request "bad --new $s (role slave or replica)"; return 1; }
    valid_name "$h" && [[ $p =~ ^[0-9]{1,5}$ ]] && valid_name "$u" || { fail invalid_request "bad --new $s"; return 1; }
    NEW_ROLE+=("$r"); NEW_HOST+=("$h"); NEW_PORT+=("$p")
  done
  for s in "${EXIST_SPEC[@]}"; do
    IFS=: read -r h p u x <<< "$s"
    [ -z "$x" ] || { fail invalid_request "bad --existing $s (<host>:<port>:<user>)"; return 1; }
    valid_name "$h" && [[ $p =~ ^[0-9]{1,5}$ ]] && valid_name "$u" || { fail invalid_request "bad --existing $s"; return 1; }
    EX_HOST+=("$h"); EX_PORT+=("$p")
  done
  for s in "${DBS_ARG[@]}"; do valid_name "$s" || { fail invalid_request "bad --db $s"; return 1; }; done
  for s in "$REPL_HOME" "$BK_PATH" "$RBK_PATH"; do
    [ -z "$s" ] || valid_path "$s" || { fail invalid_request "bad path $s"; return 1; }
  done
  # ha_port_id: in a running HA group the one of cubrid_ha.conf here, 59901 when it has none (what its heartbeat uses;
  # a job adding nodes does not change it, so the port checks use it, not --ha-port-id); a single server becoming the
  # master: --ha-port-id, else the setting, else 59901
  local hpc hm
  hpc=$(conf_get "$CUBRID/conf/cubrid_ha.conf" "[common]" ha_port_id)
  hm=$(ha_mode_of)
  case ${hm,,} in on|yes|replica) HA_PORT_ID=${hpc:-59901} ;; esac
  HA_PORT_ID=${HA_PORT_ID:-${hpc:-59901}}
  valid_name "$HA_GROUP" && [[ $HA_PORT_ID =~ ^[0-9]{1,5}$ ]] || { fail invalid_request "bad --ha-group or --ha-port-id (or ha_port_id of cubrid_ha.conf)"; return 1; }
  case $NAME_RES in auto|cubrid_hosts) ;; *) fail invalid_request "bad --name-resolution $NAME_RES (auto or cubrid_hosts)"; return 1 ;; esac
  for s in "${NODE_IP_ARG[@]}"; do
    h=${s%%=*} p=${s#*=}
    valid_name "$h" && ipv4_ok "$p" || { fail invalid_request "bad --node-ip $s"; return 1; }
    [[ " ${NEW_HOST[*]} ${EX_HOST[*]} " == *" $h "* ]] || { fail invalid_request "--node-ip $h: not a node of the job"; return 1; }
    GIVEN_IP[${h,,}]=$p
  done
  for s in "${HOSTS_ARG[@]}"; do
    EXTRA_NAMES+=("${s%%=*}")
    h=${s%%=*} p=${s#*=}
    valid_name "$h" && ipv4_ok "$p" || { fail invalid_request "bad --hosts-entry $s"; return 1; }
    GIVEN_IP[${h,,}]=$p
  done
  case $ACTION in check_options|plan|run) [ ${#NEW_HOST[@]} -ge 1 ] || { fail invalid_request "no new node (--new)"; return 1; } ;; esac
  [ "$ACTION" != check_node ] || [ $(( ${#NEW_HOST[@]} + ${#EX_HOST[@]} )) -eq 1 ] || { fail invalid_request "check_node checks one node (one --new or one --existing)"; return 1; }
  local all=" " x
  for x in "${NEW_HOST[@]}" "${EX_HOST[@]}"; do
    [[ $all == *" $x "* ]] && { fail invalid_request "$x is listed twice"; return 1; }
    all+="$x "
  done
  return 0
}

# "group@h1:h2" helpers
list_group() { printf '%s' "${1%%@*}"; }
list_hosts() { local l=${1#*@}; printf '%s' "${l//:/ }"; }
join_by() { local IFS=$1; shift; printf '%s' "$*"; }

# pk_check_all: tables without a primary key (HA does not replicate them) in each database given an account, read on
# this server with csql as that user (tty_csql: the password at its prompt). ok (dba), partial (another user sees
# only part of the tables) or failed with the reason; written to pk_check. The passwords go when it ends
pk_check_all() {
  local db u st tables lines="" q lim t_end=$((SECONDS + 120))
  q="select 'LOGIN' from db_root; select 'PKCHK|' || c.owner_name || '.' || c.class_name from db_class c where c.is_system_class = 'NO' and c.class_type = 'CLASS' and not exists (select 1 from db_index i where i.class_name = c.class_name and i.is_primary_key = 'YES')"
  for db in "${D[@]}"; do
    [ -n "${DB_ACC_USER[$db]+x}" ] || continue
    u=${DB_ACC_USER[$db]}
    if ! valid_name "$u"; then lines+="$db"$'\t'failed$'\t'"invalid user name: not used"$'\n'; continue; fi
    if [[ ${DB_ACC_PW[$db]} == *$'\n'* ]]; then lines+="$db"$'\t'failed$'\t'"the password has a line break: not used"$'\n'; continue; fi
    if ! command -v script >/dev/null 2>&1; then lines+="$db"$'\t'failed$'\t'"this server has no script command (util-linux): csql cannot be given the password"$'\n'; continue; fi
    # 30 s per database, 120 s in all (as the manager checked before)
    lim=$((t_end - SECONDS)); [ $lim -gt 30 ] && lim=30
    if [ $lim -le 0 ]; then lines+="$db"$'\t'failed$'\t'"not checked: the primary key checks took 120 s in all"$'\n'; continue; fi
    tty_csql localhost "$db" master "$q" "$u" "$lim"
    if [ "$RC" = 2 ]; then lines+="$db"$'\t'failed$'\t'"csql did not end in $lim s"$'\n'; continue; fi
    if ! printf '%s\n' "$OUT" | grep -qE "^'?LOGIN'?\$"; then lines+="$db"$'\t'failed$'\t'"login failed: $(csql_error "$OUT")"$'\n'; continue; fi
    tables=$(printf '%s\n' "$OUT" | sed -n "s/^'\{0,1\}PKCHK|\([^' ]\{1,\}\).*/\1/p" | tr '\n' ' ' | sed 's/ $//')
    st=partial; [ "${u^^}" = DBA ] && st=ok
    lines+="$db"$'\t'"$st"$'\t'"$tables"$'\n'
  done
  for db in "${!DB_ACC_PW[@]}"; do DB_ACC_PW[$db]=""; done; DB_ACC_PW=()
  printf '%s' "$lines" > "$JOB_DIR/pk_check" 2>/dev/null || log "pk_check could not be written"
}

# ------------------------------------------------ S1 precheck

L=$(uname -n)
LOCAL_STATE="" CASE_NO=0 VERSION=""
D=() NODE_LIST="" REPLICA_LIST="" SYNC_MODE="" UP_BEFORE=() OTHERS_UP=() SINGLES=()
SRC_STATE=master
NEW_SLAVES=() NEW_REPLICAS=()
declare -A DB_VOL=() DB_LOG=() DB_LOB=() DB_HOSTS=() PK_STATUS=() PK_TABLES=() PK_MSG=()
WARN=() WARN_C=() WARN_N=()
# warn <code> <node> <message>: a warning (the plan's warnings are the messages; check.json has code and node too)
warn() { WARN+=("$3"); WARN_C+=("$1"); WARN_N+=("$2"); }
# warn_items_json: the warnings as [{code, node, message}] (check.json's warnings, the plan's warning_items)
warn_items_json() {
  local i first=1
  printf '['
  for i in "${!WARN[@]}"; do
    [ $first = 1 ] || printf ','; first=0
    printf '{"code":%s,"node":%s,"message":%s}' "$(json_str "${WARN_C[$i]}")" "$(json_str "${WARN_N[$i]}")" "$(json_str "${WARN[$i]}")"
  done
  printf ']'
}

# ---- this server's check, kept by check_server for the check_node and check_options that follow (ts_*). They take it
# when nothing it depends on has changed and it is at most TS_MAX_AGE seconds old; otherwise, or when the file cannot
# be read, they read this server again. The HA mode (and the heartbeat of a slave or replica) is read every time, so a
# failover is seen. plan and run never take it.
TS_FILE="$CUBRID/tmp/ha_add_nodes/this_server"
TS_MAX_AGE=600
TS_INFO="" TS_TIME="" TS_BK="" TS_FREE=""
declare -A TS_DU=() TS_USED=()
# ts_key: what the kept check depends on, as one checksum: the account and its folders, the databases asked for, the
# job's PATH and LD_LIBRARY_PATH and those of the login shell (as info reads them), the CUBRID programs' change times,
# and the files info reads
ts_key() {
  local sh_ f
  sh_=$(getent passwd "$(id -un)" | cut -d: -f7)
  {
    printf '%s\n' "$(id -un)" "$CUBRID" "$CUBRID_DATABASES" "${DBS_ARG[*]}" "PATH=${PATH:-}" "LD_LIBRARY_PATH=${LD_LIBRARY_PATH:-}" "$sh_"
    case $sh_ in */csh|*/tcsh) "$sh_" -c env ;; *) bash -l -c env ;; esac </dev/null 2>/dev/null | grep -E '^(PATH|LD_LIBRARY_PATH|CUBRID_TMP|TMPDIR)=' | sort
    for f in "$CUBRID"/bin/cubrid "$CUBRID"/bin/cubrid_rel "$CUBRID"/bin/cub_server "$CUBRID"/bin/cub_master "$CUBRID"/lib/libcubrid.so; do
      printf '%s %s\n' "$f" "$(stat -L -c '%Y %s' "$f" 2>/dev/null)"
    done
    for f in "$CUBRID/conf/cubrid.conf" "$CUBRID/conf/cubrid_ha.conf" "$CUBRID/conf/cubrid_hosts.conf" "$CUBRID/conf/cubrid_broker.conf" "$CUBRID_DATABASES/databases.txt"; do
      printf '== %s\n' "$f"; cat "$f" 2>/dev/null
    done
  } | cksum | awk '{ print $1 "-" $2 }'
}
# ts_load: 0 when the kept check can be taken (TS_* set), 1 otherwise; any line that does not read right is a 1
ts_load() {
  local now key w a b info=0 ln
  case $ACTION in check_node|check_options) ;; *) return 1 ;; esac
  [ -f "$TS_FILE" ] && [ -r "$TS_FILE" ] || return 1
  TS_INFO="" TS_TIME="" TS_BK="" TS_FREE="" TS_DU=() TS_USED=()
  while IFS= read -r ln; do
    if [ $info = 1 ]; then TS_INFO+="$ln"$'\n'; continue; fi
    read -r w a b <<< "$ln"
    case $w in
      KEY) key=$a ;;
      TIME) [[ $a =~ ^[0-9]+$ ]] && TS_TIME=$a ;;
      BK) TS_BK=${ln#BK } ;;
      FREE) [[ $a =~ ^[0-9]+$ ]] && TS_FREE=$a ;;
      DU) [[ $b =~ ^[0-9]+$ ]] && TS_DU[$a]=$b ;;
      USED) [[ $b =~ ^[0-9]+$ ]] && TS_USED[$a]=$b ;;
      INFO) info=1 ;;
    esac
  done < "$TS_FILE" 2>/dev/null
  [ $info = 1 ] && [ -n "$TS_TIME" ] && [ -n "$TS_BK" ] && [ -n "$TS_FREE" ] && [ -n "${key:-}" ] || return 1
  [ -n "$(kv "$TS_INFO" VERSION)" ] || return 1
  now=$(date +%s)
  [ "$now" -ge "$TS_TIME" ] && [ $(( now - TS_TIME )) -le $TS_MAX_AGE ] || return 1
  [ "$key" = "$(ts_key)" ] || return 1
  return 0
}
# ts_save <free>: check_server keeps this server's check (a new file moved in place; one that cannot be written is
# left out: the next checks read this server again)
ts_save() {
  [ "$ACTION" = check_server ] || return 0
  local tmp="$TS_FILE.$BASHPID.tmp" now db
  now=$(date +%s)
  if ( umask 077
       { echo "KEY $(ts_key)"; echo "TIME $now"; echo "BK $BK_PATH"; echo "FREE $1"
         for db in "${D[@]}"; do echo "DU $db ${DB_BYTES[$db]:-0}"; [ -z "${DB_EST[$db]:-}" ] || echo "USED $db ${DB_EST[$db]}"; done
         echo INFO; printf '%s\n' "${NODE_INFO[$L]}"; } > "$tmp" ) 2>/dev/null && mv -f "$tmp" "$TS_FILE" 2>/dev/null; then
    :
  else
    rm -f "$tmp" 2>/dev/null
  fi
  return 0
}
st_precheck() {
  local want_master=$MASTER_HOST
  [ "$ACTION" != check_server ] || rm -f "$TS_FILE" 2>/dev/null
  MASTER_HOST=$L
  NODE_LOCAL[$L]=1
  local ts=0
  if ts_load; then
    ts=1; OUT=${TS_INFO%$'\n'}
    log "this server: the check of check_server $(( $(date +%s) - TS_TIME )) s ago is taken; its HA mode is read again"
  else
    on_node "$L" 60 0 info || { fail precheck_failed "cannot read this server: $OUT"; return 1; }
  fi
  NODE_INFO[$L]=$OUT
  [ -z "$(kv "$OUT" SERVERS_ERROR)" ] || { fail precheck_failed "cannot read which databases run here (cubrid server status: $(kv "$OUT" SERVERS_ERROR))"; return 1; }
  SA_L_SERVERS=$(kv "$OUT" SERVERS)
  VERSION=$(kv "$OUT" VERSION)
  [ -n "$VERSION" ] || { fail precheck_failed "cannot read the CUBRID version here"; return 1; }
  local mode db dbtxt="$CUBRID_DATABASES/databases.txt" i x
  mode=$(kv "$OUT" HA_MODE)
  read -ra UP_BEFORE <<< "$(kv "$OUT" SERVERS)"
  # the value in any case, as the engine takes it
  case ${mode,,} in
    on|yes)
      [ ${#DBS_ARG[@]} -eq 0 ] || { fail invalid_request "--db is for a single server; here the databases are ha_db_list"; return 1; }
      NODE_LIST=$(kv "$OUT" HA_NODE_LIST); REPLICA_LIST=$(kv "$OUT" HA_REPLICA_LIST); SYNC_MODE=$(kv "$OUT" HA_SYNC)
      read -ra D <<< "$(kv "$OUT" HA_DB_LIST | tr ',:' '  ')"
      [ ${#D[@]} -ge 1 ] || { fail precheck_failed "ha_db_list is empty"; return 1; }
      on_node "$L" 120 0 mode "${D[@]}" || { fail precheck_failed "cannot read the HA mode of ${D[*]} here: $(call_why)"; return 1; }
      if printf '%s\n' "$OUT" | grep -qE '^[^ ]+ standby$'; then LOCAL_STATE=slave; else LOCAL_STATE=master; fi
      for db in "${D[@]}"; do
        if [[ $LOCAL_STATE = master ]] && ! mode_is "$OUT" "$db" active; then
          fail master_not_active "$db is not the active master here: $(printf '%s\n' "$OUT" | grep "^$db ")"; return 1
        fi
      done
      ;;
    replica)
      [ ${#DBS_ARG[@]} -eq 0 ] || { fail invalid_request "--db is for a single server; here the databases are ha_db_list"; return 1; }
      NODE_LIST=$(kv "$OUT" HA_NODE_LIST); REPLICA_LIST=$(kv "$OUT" HA_REPLICA_LIST); SYNC_MODE=$(kv "$OUT" HA_SYNC)
      read -ra D <<< "$(kv "$OUT" HA_DB_LIST | tr ',:' '  ')"
      [ ${#D[@]} -ge 1 ] || { fail precheck_failed "ha_db_list is empty"; return 1; }
      LOCAL_STATE=replica ;;
    *) LOCAL_STATE=single ;;
  esac
  # cases 5 and 6: this slave or replica is the backup source; the master is remote (the master of the heartbeat
  # list here). restoreslave -s keeps the source's applied position of the master's log; the first log copy comes
  # from the master (as ha_make_slavedb.sh of the engine does)
  if [ "$LOCAL_STATE" = slave ] || [ "$LOCAL_STATE" = replica ]; then
    if [ "$LOCAL_STATE" = slave ]; then CASE_NO=5; else CASE_NO=6; fi
    SRC_STATE=$LOCAL_STATE
    on_node "$L" 120 0 mode "${D[@]}" || { fail precheck_failed "cannot read the HA mode of ${D[*]} here: $(call_why)"; return 1; }
    for db in "${D[@]}"; do
      mode_is "$OUT" "$db" standby || { fail precheck_failed "$db is not running as standby here (the backup source): $(printf '%s\n' "$OUT" | grep "^$db ")"; return 1; }
    done
    on_node "$L" 60 0 hb_status || { fail precheck_failed "cannot read the heartbeat status here (to find the master): $(call_why)"; return 1; }
    MASTER_HOST=$(printf '%s\n' "$OUT" | sed -n 's/^[[:space:]]*Node \([^ ]*\) (priority [0-9]*, state master).*/\1/p' | head -1)
    [ -n "$MASTER_HOST" ] || { fail precheck_failed "no master in the heartbeat list here: $(printf '%s\n' "$OUT" | grep -E '^[[:space:]]*Node ' | tr -s ' ' | tr '\n' ';')"; return 1; }
    [[ " $(list_hosts "$NODE_LIST") " == *" $MASTER_HOST "* ]] || { fail precheck_failed "the master $MASTER_HOST is not in ha_node_list ($NODE_LIST)"; return 1; }
    if [ "$LOCAL_STATE" = replica ]; then
      warn backup_on_replica "$L" "the backup source $L is a replica: the engine removes its archive logs freely (force_remove_log_archives=yes), so a long backup there can fail; for a large database run the job on the master or a slave"
    fi
  fi
  if [ -n "$want_master" ] && [ "$want_master" != "$MASTER_HOST" ]; then
    fail precheck_failed "--master-host $want_master is not the master ($MASTER_HOST)"; return 1
  fi
  for i in "${!NEW_HOST[@]}"; do
    [ "${NEW_ROLE[$i]}" = slave ] && NEW_SLAVES+=("${NEW_HOST[$i]}") || NEW_REPLICAS+=("${NEW_HOST[$i]}")
  done
  if [ "$LOCAL_STATE" = single ]; then
    [ ${#DBS_ARG[@]} -ge 1 ] || { fail invalid_request "this server is not HA: give the databases to put into HA with --db"; return 1; }
    [ -z "$(kv "${NODE_INFO[$L]}" HA_NODE_LIST)" ] || { fail precheck_failed "cubrid_ha.conf already has ha_node_list; fix the HA settings by hand first"; return 1; }
    [ ${#EX_HOST[@]} -eq 0 ] || { fail invalid_request "a single server has no existing nodes"; return 1; }
    D=("${DBS_ARG[@]}")
    for db in "${D[@]}"; do
      [ -z "$(conf_get "$CUBRID/conf/cubrid.conf" "[@$db]" ha_mode)" ] || { fail precheck_failed "cubrid.conf sets ha_mode in [@$db]; remove it first"; return 1; }
    done
    # once HA is on, an ha_mode in this host's section of cubrid_ha.conf wins over [common], which the job sets
    [ -z "$(ha_host_mode)" ] || { fail precheck_failed "cubrid_ha.conf sets ha_mode in the section of this host ([%$(uname -n)|...]), which wins over [common] once HA is on; the job sets ha_mode in [common] only: move it to [common] or remove it first"; return 1; }
    NODE_LIST="$HA_GROUP@$L"; REPLICA_LIST=""; SYNC_MODE=sync
    OTHERS_UP=() SINGLES=()
    for x in "${UP_BEFORE[@]}"; do [[ " ${D[*]} " == *" $x "* ]] || OTHERS_UP+=("$x"); done
    # row 114: a databases.txt that cannot be read is the cause here, not a later check
    [ -r "$dbtxt" ] || { fail precheck_failed "cannot read $dbtxt"; return 1; }
    while read -r x _; do
      [ -n "$x" ] && [[ $x != \#* ]] && [[ " ${D[*]} " != *" $x "* ]] && [[ " ${SINGLES[*]} " != *" $x "* ]] && SINGLES+=("$x")
    done < "$dbtxt"
    if [ ${#NEW_SLAVES[@]} -ge 1 ]; then CASE_NO=1; else CASE_NO=2; fi
  else
    if [ "$LOCAL_STATE" = master ]; then
      if [ ${#NEW_SLAVES[@]} -ge 1 ]; then CASE_NO=3; else CASE_NO=4; fi
    fi
    # the existing nodes must be exactly the other members of both lists
    local want=() h
    for h in $(list_hosts "$NODE_LIST"); do [ "$h" = "$L" ] || want+=("$h"); done
    [ -z "$REPLICA_LIST" ] || for h in $(list_hosts "$REPLICA_LIST"); do [ "$h" = "$L" ] || want+=("$h"); done
    for h in "${want[@]}"; do
      [ "$PARTIAL" = 1 ] && continue
      [[ " ${EX_HOST[*]} " == *" $h "* ]] || { fail precheck_failed "$h is in this server's HA lists; give it with --existing so it learns the new nodes"; return 1; }
    done
    for h in "${EX_HOST[@]}"; do
      [[ " ${want[*]} " == *" $h "* ]] || { fail precheck_failed "$h is not in this server's ha_node_list ($NODE_LIST) or ha_replica_list ($REPLICA_LIST)"; return 1; }
    done
    for h in "${NEW_HOST[@]}"; do
      [[ " $L ${want[*]} " != *" $h "* ]] || { fail precheck_failed "$h is already in the HA lists"; return 1; }
    done
    # the existing nodes in the order of the lists (slaves by priority, then replicas), whatever the input order
    local oh=() op=() orl=() j
    for h in "${want[@]}"; do
      for j in "${!EX_HOST[@]}"; do
        [ "${EX_HOST[$j]}" = "$h" ] || continue
        oh+=("$h"); op+=("${EX_PORT[$j]}")
        if [ "$h" = "$MASTER_HOST" ]; then orl+=(master)
        elif [[ " $(list_hosts "$NODE_LIST") " == *" $h "* ]]; then orl+=(slave); else orl+=(replica); fi
      done
    done
    EX_HOST=("${oh[@]}"); EX_PORT=("${op[@]}"); EX_ROLE=("${orl[@]}")
  fi
  for db in "${D[@]}"; do
    local line
    line=$(awk -v db="$db" '{ t=$0; sub(/^[ \t]+/, "", t); split(t, g, /[ \t]+/) } t !~ /^#/ && g[1] == db { print t; exit }' "$dbtxt")
    read -r _ DB_VOL[$db] DB_HOSTS[$db] DB_LOG[$db] DB_LOB[$db] <<< "$line"
    valid_path "${DB_VOL[$db]:-x}" && valid_path "${DB_LOG[$db]:-x}" || { fail precheck_failed "databases.txt has no usable line for $db"; return 1; }
    if grep -qs "^$db[[:space:]]" "$CUBRID/conf/autobackupdb.conf" "$CUBRID/conf/autoaddvoldb.conf"; then
      warn manager_auto_jobs "$L" "$db has automatic backup or volume adding set in the manager; avoid running them while this job runs"
    fi
  done
  # how HA runs here before the job (the rollback's HA check); a single server has none
  [ "$ACTION" = run ] && [ "$LOCAL_STATE" != single ] && ha_before_note "$L"
  # HA replicates only tables with a primary key: checked with the database logins of the screen (check_server,
  # plan), into pk_check in the job folder ("db<TAB>ok|partial|failed<TAB>tables or message")
  # (the other actions do not check them: no pk_* warning there)
  case $ACTION in check_server|plan) [ ${#DB_ACC_USER[@]} -gt 0 ] && pk_check_all ;; esac
  local st rest
  local pkdbs=(); case $ACTION in check_server|plan) pkdbs=("${D[@]}") ;; esac
  for db in "${pkdbs[@]}"; do
    IFS=$'\t' read -r _ st rest < <(awk -F'\t' -v d="$db" '$1 == d' "$JOB_DIR/pk_check" 2>/dev/null)
    case ${st:-} in
      ok) PK_STATUS[$db]=ok; PK_TABLES[$db]=$rest
          [ -n "$rest" ] && warn pk_missing "$L" "$db: tables without a primary key are not replicated: $rest" ;;
      partial) PK_STATUS[$db]=partial; PK_TABLES[$db]=$rest
          warn pk_partial "$L" "$db: not a dba account, only part of the tables checked${rest:+; without a primary key: $rest}" ;;
      failed) PK_STATUS[$db]=failed; PK_MSG[$db]=$rest; warn pk_check_failed "$L" "$db: primary keys not checked ($rest)" ;;
      *) PK_STATUS[$db]=not_logged_in; warn pk_not_logged_in "$L" "$db: primary keys not checked (not logged in)" ;;
    esac
  done
  BK_PATH=${BK_PATH:-$CUBRID_DATABASES}; BK_PATH=${BK_PATH%/}; [[ $BK_PATH == */ha_add_nodes_backup ]] || BK_PATH+=/ha_add_nodes_backup
  [ "$LOCAL_STATE" = single ] || check_ha_values || return 1
  # backup room here: the size of the databases' volumes
  local need=0 free sz
  # the kept check has the size of every database here, or none is taken
  if [ $ts = 1 ]; then for db in "${D[@]}"; do [ -n "${TS_DU[$db]:-}" ] || ts=0; done; fi
  if [ $ts = 1 ]; then
    for db in "${D[@]}"; do DB_BYTES[$db]=${TS_DU[$db]}; need=$(( need + TS_DU[$db] )); [ -z "${TS_USED[$db]:-}" ] || DB_EST[$db]=${TS_USED[$db]}; done
  else
    for db in "${D[@]}"; do sz=$(du -sk "${DB_VOL[$db]}" 2>/dev/null | awk '{ print $1 * 1024 }'); DB_BYTES[$db]=${sz:-0}; need=$(( need + ${sz:-0} )); done
  fi
  # another backup folder than the kept check's (check_options): its free room is read
  if [ $ts = 1 ] && [ "$TS_BK" = "$BK_PATH" ]; then
    free=$TS_FREE
  else
    on_node "$L" 60 0 free "$BK_PATH" || { fail precheck_failed "cannot read the free room of $BK_PATH: $(call_why)"; return 1; }
    free=$(printf '%s\n' "$OUT" | grep -E '^[0-9]+$' | tail -1)
  fi
  JOB[backup_bytes]=$need
  # a closer estimate of each backup: the used data pages (the backup source is this server)
  local w
  # row 115: an estimate that could not be read is said (the plan shows only the upper bound for that database)
  if [ $ts = 0 ] && on_node "$L" 300 0 used_bytes "${D[@]}"; then
    while read -r w db sz; do [ "$w" = USED ] && [[ $sz =~ ^[0-9]+$ ]] && DB_EST[$db]=$sz; done <<< "$OUT"
  fi
  local noest=()
  for db in "${D[@]}"; do [ -n "${DB_EST[$db]:-}" ] || noest+=("$db"); done
  [ ${#noest[@]} -eq 0 ] || warn db_size_unknown "$L" "the used size of ${noest[*]} could not be read (cubrid spacedb): the plan shows only the size of the volume folder"
  [ "${free:-0}" -gt "$need" ] || { fail no_room "not enough room in $BK_PATH (${free:-0} bytes free, about $need needed)"; return 1; }
  ts_save "${free:-0}"
  for i in "${!EX_HOST[@]}"; do NODE_LOCAL[${EX_HOST[$i]}]=0; done
  for i in "${!NEW_HOST[@]}"; do NODE_LOCAL[${NEW_HOST[$i]}]=0; done
  log "this server: $L ($LOCAL_STATE), CUBRID $VERSION, databases ${D[*]}, case $CASE_NO"
  return 0
}

# the HA settings copied to the new nodes have to pass the node script's value check (letters, digits, @:,._/-)
check_ha_values() {
  local k v bad=""
  while IFS=$'\t' read -r k v; do
    [ -n "$k" ] || continue
    [[ $k =~ ^[a-z_]+$ && $v =~ ^[A-Za-z0-9@:,._/-]*$ ]] || bad+="$k=$v "
  done < <(conf_pairs "$CUBRID/conf/cubrid_ha.conf" "[common]")
  [ -z "$bad" ] || { fail precheck_failed "cubrid_ha.conf has values the node script does not take: $bad"; return 1; }
}

# ------------------------------------------------ S2 node checks

declare -A N_SCRIPT_VERSION=()   # each node's script version line (check_node shows it)
PF_PATHS=()   # "host<TAB>path<TAB>writable true|false<TAB>free bytes<TAB>bytes needed on its filesystem" (check_node)
declare -A N_CUBDB=() N_HOME=() N_MASTER=() N_COPYBASE=() N_OTHERS_UP=() N_OTHERS_REG=() NV=() NLG=() NLOB=()
ENV_DIFF=() HA_DIFF=()   # "host<TAB>key<TAB>its value<TAB>this server's value" (warnings, plan env_diffs / ha_param_diffs)
ENV_MISMATCH=()          # the same form: account and paths that differ from this server (refusal, plan env_mismatch)
declare -A DB_BYTES=()   # the size of each database's volume folder (an upper bound of its backup)
declare -A DB_EST=()     # its permanent data pages in use (spacedb): closer, a backup is often smaller still
ARV_CHECK=()   # "db<TAB>force<TAB>max<TAB>count<TAB>per hour<TAB>window s<TAB>status<TAB>message" (plan archive_check)

# archive_check: can the master remove an archive the new nodes still need before they copy from it? A new node
# starts copying the master's log at the backup's position only at S14. Until then nothing holds those archives:
# with force_remove_log_archives=no the server keeps what the slowest attached log copy (copylogdb) still needs,
# and keeps everything when none is attached (log_page_buffer.c logpb_remove_archive_logs_exceed_limit); with yes,
# or with attached copies that are caught up, only the newest log_max_archives remain. So the risk is: more than
# log_max_archives archives made between the backup and S14 (rate: the master's recent archives). Only warns; an
# archive that is really gone fails S14 (archive_gone).
archive_check() {
  local line db force max cnt first last per win need st msg
  on_node "$MASTER_HOST" 60 0 archive_info "${D[@]}" || { warn archive_check_failed "$MASTER_HOST" "the master's archive logs could not be checked: $(one_line "$OUT" | cut -c1-200)"; return 0; }
  # the window: the transfer at the limit (upper bound; 100 MB/s without a limit) and 10 minutes for backup, restore
  # and the first copy
  local rate=$(( TRANSFER_MB > 0 ? TRANSFER_MB * 1048576 : 104857600 )) others
  # the nodes that copy the master's log now (a single server or a one-node HA group: none)
  others=$(( $(list_hosts "$NODE_LIST" | wc -w) + $(list_hosts "$REPLICA_LIST" | wc -w) - 1 ))
  [ "$others" -lt 0 ] && others=0
  win=$(( (${JOB[backup_bytes]:-0} * ${#NEW_HOST[@]} + rate - 1) / rate + 600 ))
  while read -r line; do
    set -- $line
    [ "${1:-}" = ARV ] || continue
    db=$2 force=$3 max=$4 cnt=$5 first=$6 last=$7 per=$8
    st=ok msg=""
    if [ "$max" = 2147483647 ]; then
      msg="log_max_archives is not set: archives are not removed"
    elif [ "$force" = no ] && [ "$others" -eq 0 ]; then
      msg="no other node copies from the master until the new nodes do: force_remove_log_archives=no keeps every archive"
    elif [ "$per" = - ]; then
      st=warn; msg="only the newest $max archives are kept (force_remove_log_archives=$force) and the rate is unknown ($cnt archives); if the master writes much during the work, raise log_max_archives there first"
    else
      need=$(( (per * win + 3599) / 3600 ))
      if [ "$need" -ge "$max" ]; then
        st=warn; msg="about $need archives may be made in about $(( win / 60 )) minutes of work ($per per hour), more than log_max_archives=$max kept: the archive a new node starts from can be removed; raise log_max_archives on the master for the work"
      else
        msg="about $need archives in about $(( win / 60 )) minutes ($per per hour), within log_max_archives=$max"
      fi
    fi
    [ "$force" = yes ] && [ "$max" != 2147483647 ] && [ "$st" = ok ] && { st=warn; msg="force_remove_log_archives=yes on the master: archives are removed beyond log_max_archives=$max whatever the slaves still need; $msg"; }
    ARV_CHECK+=("$db"$'\t'"$force"$'\t'"$max"$'\t'"$cnt"$'\t'"$per"$'\t'"$win"$'\t'"$st"$'\t'"$msg")
    [ "$st" = warn ] && warn archive_warning "$MASTER_HOST" "$db on $MASTER_HOST: $msg"
  done <<< "$OUT"
}

# compare_env <host>: the login environment the manual asks to be the same on every node (PATH, LD_LIBRARY_PATH,
# CUBRID_TMP, TMPDIR). Each node's own $CUBRID is read as "$CUBRID" first: the installation folder may differ per
# node. A difference only warns.
compare_env() {
  local h=$1 key mine theirs lc hc
  lc=$(kv "${NODE_INFO[$L]}" CUBRID); hc=$(kv "${NODE_INFO[$h]}" CUBRID)
  for key in PATH LD_LIBRARY_PATH CUBRID_TMP TMPDIR; do
    mine=$(kv "${NODE_INFO[$L]}" "ENV_$key"); theirs=$(kv "${NODE_INFO[$h]}" "ENV_$key")
    [ -n "$lc" ] && mine=${mine//$lc/\$CUBRID}
    [ -n "$hc" ] && theirs=${theirs//$hc/\$CUBRID}
    [ "$mine" = "$theirs" ] && continue
    ENV_DIFF+=("$h"$'\t'"$key"$'\t'"$theirs"$'\t'"$mine")
    warn env_differs "$h" "$h: $key differs from this server (there: ${theirs:-not set}; here: ${mine:-not set})"
  done
}

# env_match <host> <its ha_copy_log_base>: every node runs with the same account and paths as this server (the manual's
# HA setup; nodes with another account or home are not supported): the account, $CUBRID, $CUBRID_DATABASES, $HOME and
# the replication log folder (ha_copy_log_base as it takes effect: an unset one is $CUBRID_DATABASES; a new node's is
# what the job writes). Differences are collected (ENV_MISMATCH); the checks refuse them all at once after S2.
env_match() {
  local h=$1 k mine theirs
  local -A here=([account]="$(kv "${NODE_INFO[$L]}" ACCOUNT)" ['$CUBRID']="$(kv "${NODE_INFO[$L]}" CUBRID)"
    ['$CUBRID_DATABASES']="$(kv "${NODE_INFO[$L]}" CUBRID_DATABASES)" ['$HOME']="$(kv "${NODE_INFO[$L]}" HOME_DIR)"
    [ha_copy_log_base]="${N_COPYBASE[$L]}")
  local -A there=([account]="$(kv "${NODE_INFO[$h]}" ACCOUNT)" ['$CUBRID']="$(kv "${NODE_INFO[$h]}" CUBRID)"
    ['$CUBRID_DATABASES']="$(kv "${NODE_INFO[$h]}" CUBRID_DATABASES)" ['$HOME']="$(kv "${NODE_INFO[$h]}" HOME_DIR)"
    [ha_copy_log_base]="$2")
  for k in account '$CUBRID' '$CUBRID_DATABASES' '$HOME' ha_copy_log_base; do
    mine=${here[$k]%/} theirs=${there[$k]%/}
    # "." (no ha_copy_log_base, no $CUBRID_DATABASES): the log copies would go to whatever folder HA starts in
    [ "$k" = ha_copy_log_base ] && [ "$mine" = . ] && mine='. (not set: no ha_copy_log_base and no $CUBRID_DATABASES)'
    [ "$k" = ha_copy_log_base ] && [ "$theirs" = . ] && theirs='. (not set: no ha_copy_log_base and no $CUBRID_DATABASES)'
    [ "$mine" = "$theirs" ] && [[ $mine != .* ]] && continue
    ENV_MISMATCH+=("$h"$'\t'"$k"$'\t'"$theirs"$'\t'"$mine")
  done
}

# env_mismatch_msg [<host>]: one message for every difference, node by node (or of one node)
env_mismatch_msg() {
  local r h k v lv last="" out=""
  for r in "${ENV_MISMATCH[@]}"; do
    h=${r%%$'\t'*}; r=${r#*$'\t'}; k=${r%%$'\t'*}; r=${r#*$'\t'}; v=${r%%$'\t'*}; lv=${r#*$'\t'}
    [ -z "${1:-}" ] || [ "$h" = "$1" ] || continue
    if [ "$h" != "$last" ]; then out+="${out:+; }$h: "; last=$h; else out+=", "; fi
    out+="$k differs from this server (there: ${v:-not set}, here: ${lv:-not set})"
  done
  printf '%s; every node needs the same account and paths as this server' "$out"
}

# compare_ha_params <host>: an existing node's cubrid_ha.conf against this server's. The manual asks every HA
# parameter but ha_mode, ha_copy_sync_mode and ha_ping_hosts to be the same; the node lists are compared (strictly)
# in st_node_check and ha_copy_log_base is per node. A difference only warns.
compare_ha_params() {
  local h=$1 k v mine theirs
  declare -A a=() b=()
  while IFS= read -r v; do v=${v#HA_PARAM=}; a[${v%%=*}]=${v#*=}; done < <(printf '%s\n' "${NODE_INFO[$L]}" | grep '^HA_PARAM=')
  while IFS= read -r v; do v=${v#HA_PARAM=}; b[${v%%=*}]=${v#*=}; done < <(printf '%s\n' "${NODE_INFO[$h]}" | grep '^HA_PARAM=')
  for k in $(printf '%s\n' "${!a[@]}" "${!b[@]}" | sort -u); do
    case $k in ha_mode|ha_copy_sync_mode|ha_ping_hosts|ha_node_list|ha_replica_list|ha_copy_log_base) continue ;; esac
    mine=${a[$k]-}; theirs=${b[$k]-}
    [ "$mine" = "$theirs" ] && continue
    HA_DIFF+=("$h"$'\t'"$k"$'\t'"$theirs"$'\t'"$mine")
    warn ha_param_differs "$h" "$h: cubrid_ha.conf $k differs from this server (there: ${theirs:-not set}; here: ${mine:-not set})"
  done
}

# a path of this server rebased onto a new node: under its $CUBRID_DATABASES if it is under ours, else as it is
# ------------------------------------------------ names (cubrid_hosts.conf)

# The names the nodes' CUBRID looks up: the HA nodes, localhost, the hosts of databases.txt, the brokers'
# PREFERRED_HOSTS and ha_tcp_ping_hosts, of every node (each node's file gets the whole table). The address of a
# name: the one the request gives, else what the nodes use now (their cubrid_hosts.conf where use_user_hosts=yes,
# else the OS); the nodes that do not know a name are left out of the comparison.
NAME_USED=""
H_NAMES=() H_ENTRIES=()   # lower-case keys in order; "name=ip" for hosts_write
declare -A H_DISP=() H_USED=() H_IP=() H_BYNODE=() H_PROB=() H_MSG=() H_CONS=() F_LINE=() F_IP=()
NAME_FAIL_CODE="" NAME_FAIL_MSG="" NAME_ERRS=()   # NAME_ERRS: "code<TAB>message" per name (check.json errors)
RP_PLAN=()   # "host<TAB>reason codes" the plan expects (a cub_master that keeps running on the old content)

is_yes() { case ${1,,} in yes|y|1|true|on) return 0 ;; esac; return 1; }
fqdn_ok() {   # the engine's host name rule for cubrid_hosts.conf
  local s=$1 l
  [ ${#s} -le 255 ] && [[ $s =~ ^[A-Za-z0-9.-]+$ ]] && ! ipv4_ok "$s" || return 1
  local IFS=.
  for l in $s; do [[ $l =~ ^[A-Za-z0-9]([A-Za-z0-9-]*[A-Za-z0-9])?$ ]] && [ ${#l} -le 63 ] || return 1; done
  [[ $s != .* && $s != *. && $s != *..* ]]
}
name_add() {   # name_add <name> <used_by>
  local n=$1 k
  [ -n "$n" ] || return 0
  ipv4_ok "$n" && return 0
  k=${n,,}
  [ -n "${H_DISP[$k]:-}" ] || { H_DISP[$k]=$n; H_NAMES+=("$k"); }
  [[ " ${H_USED[$k]:-} " == *" $2 "* ]] || H_USED[$k]+="${H_USED[$k]:+ }$2"
}
node_lines() { printf '%s\n' "$1" | sed -n "s/^$2=//p"; }   # every line of a key (kv takes the first)

# hosts_code <problem>: the code of a name problem, one per problem, the same as an error (cubrid_hosts) or a warning
# (os_hosts)
hosts_code() {
  case $1 in
    unresolved|loopback|inconsistent|conflict|ip_shared) echo "hosts_$1" ;;
    *) echo hosts_invalid ;;
  esac
}
# name_auto: what --name-resolution auto comes to: cubrid_hosts for a single server becoming the master (a new group
# starts on cubrid_hosts.conf) or when a node is already on use_user_hosts=yes (its names come from cubrid_hosts.conf,
# so every node gets the file), else os_hosts (/etc/hosts, DNS; nothing written)
name_auto() {
  local h
  [ "$LOCAL_STATE" = single ] && { echo cubrid_hosts; return; }
  for h in "$L" "${EX_HOST[@]}" "${NEW_HOST[@]}"; do is_yes "$(kv "${NODE_INFO[$h]}" USE_USER_HOSTS)" && { echo cubrid_hosts; return; }; done
  echo os_hosts
}
# name_mode: how the nodes find each other by name, once every node was read: cubrid_hosts when asked for, else
# name_auto (a running group taken to cubrid_hosts by a node on use_user_hosts=yes: said in a warning)
name_mode() {
  [ -z "$NAME_USED" ] || return 0
  local h
  NAME_USED=$NAME_RES
  [ "$NAME_USED" = cubrid_hosts ] && return 0
  NAME_USED=$(name_auto)
  [ "$NAME_USED" = cubrid_hosts ] && [ "$LOCAL_STATE" != single ] || return 0
  for h in "$L" "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
    is_yes "$(kv "${NODE_INFO[$h]}" USE_USER_HOSTS)" || continue
    warn user_hosts_in_use "$h" "$h already finds names with cubrid_hosts.conf (use_user_hosts=yes): the job writes the names to cubrid_hosts.conf on every node"
    return 0
  done
  return 0
}
# os_names_check: with os_hosts every node, this server too, has to find every node's name (nothing is written for
# them); a node that cannot refuses the job (precheck_failed, OS_NAME_NODE). After the node checks (name_mode needs
# every node)
OS_NAME_NODE=""
os_names_check() {
  name_mode
  [ "$NAME_USED" = os_hosts ] || return 0
  local h
  for h in "$L" "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
    OS_NAME_NODE=$h
    on_node "$h" 60 0 resolve $(all_names) || { fail precheck_failed "$h: $OUT"; return 1; }
    [ -z "$(kv "$OUT" UNRESOLVED)" ] || { fail precheck_failed "$h cannot resolve: $(kv "$OUT" UNRESOLVED)"; return 1; }
  done
  OS_NAME_NODE=""
}

name_check() {
  local h k v x n ip info vals loop count cnt=0 all=("$L" "${EX_HOST[@]}" "${NEW_HOST[@]}") ask=()
  local -A byn=() seen_ip=()
  name_mode
  for h in "${all[@]}"; do name_add "$h" ha_node; done
  name_add localhost localhost
  for x in "${EXTRA_NAMES[@]}"; do name_add "$x" request; done
  for h in "${all[@]}"; do
    info=${NODE_INFO[$h]}
    while IFS= read -r v; do v=${v#*:}; for x in ${v//:/ }; do name_add "$x" databases_txt; done; done < <(node_lines "$info" DBHOST)
    for x in $(kv "$info" PREFERRED); do name_add "$x" preferred_hosts; done
    for x in $(kv "$info" TCP_PING); do name_add "$x" ha_tcp_ping_hosts; done
    while read -r ip n; do
      [ -n "$n" ] || continue
      [ -n "${F_LINE["$h ${n,,}"]:-}" ] || F_LINE["$h ${n,,}"]=$ip
      [ -n "${F_IP["$h $ip"]:-}" ] || F_IP["$h $ip"]=${n,,}
    done < <(node_lines "$info" HOSTS_LINE)
  done
  for k in "${H_NAMES[@]}"; do valid_name "${H_DISP[$k]}" && ask+=("${H_DISP[$k]}"); done
  for h in "${all[@]}"; do
    if ! on_node "$h" 60 0 getent_ips "${ask[@]}"; then warn name_lookup_failed "$h" "$h: the names could not be looked up there: $(w=$(call_why); [ "$CANCEL_KILLED" = 1 ] && w="cancelled"; printf '%s' "${w:-no output, exit $RC}")"; continue; fi
    while read -r x n ip; do [ "$x" = IP ] && [ "$ip" != - ] && byn["$h ${n,,}"]=$ip; done <<< "$OUT"
  done
  for k in "${H_NAMES[@]}"; do
    vals=" " loop=0 count=0 H_BYNODE[$k]=""
    for h in "${all[@]}"; do
      if is_yes "$(kv "${NODE_INFO[$h]}" USE_USER_HOSTS)"; then v=${F_LINE["$h $k"]:-}; else v=${byn["$h $k"]:-}; fi
      H_BYNODE[$k]+="$h=$v "
      [ -n "$v" ] || continue
      if [ "$k" != localhost ] && [[ $v == 127.* ]]; then loop=1; continue; fi
      [[ $vals == *" $v "* ]] || { vals+="$v "; count=$((count + 1)); }
    done
    H_IP[$k]="" H_PROB[$k]="" H_MSG[$k]="" H_CONS[$k]=true
    [ $count -le 1 ] || H_CONS[$k]=false
    if [ -n "${GIVEN_IP[$k]:-}" ]; then
      H_IP[$k]=${GIVEN_IP[$k]}
      [ $count -eq 0 ] || [ "$vals" = " ${H_IP[$k]} " ] || H_CONS[$k]=false
    elif [ "$k" = localhost ]; then H_IP[$k]=127.0.0.1
    elif [ $count -eq 1 ]; then v=${vals# }; H_IP[$k]=${v% }
    elif [ $count -gt 1 ]; then H_PROB[$k]=inconsistent; H_MSG[$k]="the nodes have different addresses for it:${vals% }"
    elif [ $loop = 1 ]; then H_PROB[$k]=loopback; H_MSG[$k]="only a loopback address (127.x) for it; the other nodes cannot reach that"
    else H_PROB[$k]=unresolved; H_MSG[$k]="no node knows its address"
    fi
    if [ -z "${H_PROB[$k]}" ] && ! fqdn_ok "${H_DISP[$k]}"; then
      H_PROB[$k]=invalid_name; H_MSG[$k]="cubrid_hosts.conf takes letters, digits, '-' and '.' only (labels up to 63)"
    fi
    ip=${H_IP[$k]}
    if [ -z "${H_PROB[$k]}" ] && [ -n "$ip" ]; then
      if [ -n "${seen_ip[$ip]:-}" ]; then
        H_PROB[$k]=ip_shared; H_MSG[$k]="$ip is also ${H_DISP[${seen_ip[$ip]}]}; cubrid_hosts.conf keeps one name per address"
      else
        seen_ip[$ip]=$k
      fi
      for h in "${all[@]}"; do
        x=${F_LINE["$h $k"]:-}
        if [ -n "$x" ] && [ "$x" != "$ip" ]; then H_PROB[$k]=conflict; H_MSG[$k]="cubrid_hosts.conf of $h has $x for it"; break; fi
        x=${F_IP["$h $ip"]:-}
        if [ -n "$x" ] && [ "$x" != "$k" ]; then H_PROB[$k]=conflict; H_MSG[$k]="cubrid_hosts.conf of $h has $ip for $x"; break; fi
      done
    fi
    [ -n "${H_PROB[$k]}" ] || H_ENTRIES+=("${H_DISP[$k]}=$ip")
    if [ -n "${H_PROB[$k]}" ]; then
      cnt=$((cnt + 1))
      if [ "$NAME_USED" = cubrid_hosts ]; then
        [ -n "$NAME_FAIL_CODE" ] || NAME_FAIL_CODE=$(hosts_code "${H_PROB[$k]}")
        NAME_FAIL_MSG+="${NAME_FAIL_MSG:+; }${H_DISP[$k]}: ${H_MSG[$k]}"
        NAME_ERRS+=("$(hosts_code "${H_PROB[$k]}")"$'\t'"${H_DISP[$k]}: ${H_MSG[$k]}")
      elif [ "${H_PROB[$k]}" != unresolved ] && [ "${H_PROB[$k]}" != invalid_name ]; then
        warn "$(hosts_code "${H_PROB[$k]}")" "" "${H_DISP[$k]}: ${H_MSG[$k]}"
      fi
    fi
  done
  [ "$NAME_USED" = cubrid_hosts ] || return 0
  # the nodes whose cub_master keeps running through the job (it read the files when it started)
  local codes adds master_keeps
  for h in "$L" "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
    adds=0 codes=""
    for k in "${H_NAMES[@]}"; do
      [ -n "${H_PROB[$k]}" ] && continue
      [ -n "${F_LINE["$h $k"]:-}" ] || { adds=1; break; }
    done
    [ $adds = 1 ] || ! is_yes "$(kv "${NODE_INFO[$h]}" USE_USER_HOSTS)" || continue
    master_keeps=1
    [ "$(kv "${NODE_INFO[$h]}" CUB_MASTER)" = yes ] || master_keeps=0
    if [[ " ${NEW_HOST[*]} " == *" $h "* ]]; then [ "$START_HA" = 0 ] || master_keeps=0
    elif [ "$LOCAL_STATE" = single ]; then master_keeps=0
    fi
    if [ $master_keeps = 1 ]; then
      [ $adds = 1 ] && codes=hosts_added
      is_yes "$(kv "${NODE_INFO[$h]}" USE_USER_HOSTS)" || codes+="${codes:+,}use_user_hosts_changed"
    fi
    [ "$(kv "${NODE_INFO[$h]}" BROKER)" = yes ] && codes+="${codes:+,}broker_restart"
    [ -n "$codes" ] && RP_PLAN+=("$h"$'\t'"$codes")
  done
  return 0
}

# hosts_step <no> <host> <peer or -> <cub_master keeps running 0|1> <record cubrid.conf 0|1>: the job's names into
# the node's cubrid_hosts.conf, use_user_hosts=yes, and a test with a new CUBRID process (node action hosts_write)
hosts_step() {
  local no=$1 h=$2 peer=$3 keep=$4 rec=$5 cubrid added was master codes=""
  [ "$NAME_USED" = cubrid_hosts ] || return 0
  cubrid=$(kv "${NODE_INFO[$h]}" CUBRID)
  [ "$rec" = 1 ] && undo_add "$no" "$h" undo_file "$cubrid/conf/cubrid.conf" "$TAG.$no"
  undo_add "$no" "$h" undo_file "$cubrid/conf/cubrid_hosts.conf" "$TAG.$no"
  if ! on_node "$h" 120 0 hosts_write "$TAG.$no" "$peer" "${H_ENTRIES[@]}"; then
    case $OUT in
      *CONFLICT*) fail hosts_conflict "$h: $(printf '%s\n' "$OUT" | sed -n 's/^CONFLICT //p' | head -1)" ;;
      *INVALID*) fail hosts_invalid "$h cubrid_hosts.conf: $(printf '%s\n' "$OUT" | sed -n 's/^INVALID //p' | head -1)" ;;
      *PRETEST_FAILED*) fail name_pretest_failed "$h: $(printf '%s\n' "$OUT" | sed -n 's/^PRETEST_FAILED //p' | head -1)" ;;
      *) fail config_edit_failed "$h cubrid_hosts.conf: $(one_line "$OUT" | cut -c1-300)" ;;
    esac
    return 1
  fi
  added=$(printf '%s\n' "$OUT" | sed -n 's/^ADDED //p'); was=$(printf '%s\n' "$OUT" | sed -n 's/^WAS //p')
  master=$(printf '%s\n' "$OUT" | sed -n 's/^MASTER //p'); broker=$(printf '%s\n' "$OUT" | sed -n 's/^BROKER //p')
  log "$h cubrid_hosts.conf: added ${added:-nothing}, use_user_hosts was ${was:-no}"
  # row 200: the names were loaded, but a node not yet in HA cannot try its peer: said in the plan's warnings and log
  if [[ $OUT == *"PRETEST settings_only"* ]]; then
    warn peer_not_tried "$h" "$h: cubrid_hosts.conf was loaded, but the peer name could not be tried there (HA is not on yet): it is tried when HA starts"
    log "$h: the new cubrid_hosts.conf loaded; the peer name was not tried (ha_mode is not on there yet)"
  fi
  # the full restart restarts this node's cub_master and broker: nothing left pending
  [ "$FULL_RESTART" = 1 ] && fr_existing "$h" && return 0
  [ -n "$added" ] || ! is_yes "$was" || return 0
  local detail=""
  if [ "$keep" = 1 ] && [ "$master" = yes ]; then
    [ -n "$added" ] && codes=hosts_added
    is_yes "$was" || codes+="${codes:+,}use_user_hosts_changed"
    detail="cub_master runs on the old host name settings${added:+ (new names: $added)}"
  fi
  # the job never restarts brokers: their CAS keep the old lookups until cubrid broker restart
  if [ "$broker" = yes ]; then
    codes+="${codes:+,}broker_restart"
    detail+="${detail:+; }the broker's CAS keep the old lookups until cubrid broker restart"
  fi
  [ -n "$codes" ] && printf '%s\t%s\t%s\n' "$h" "$codes" "$detail" >> "$JOB_DIR/restart_pending" && status_json_write "$JOB_DIR"
  return 0
}

node_path() {   # node_path <host> <path>
  local p=$2
  case $p in
    "$CUBRID_DATABASES") printf '%s' "${N_CUBDB[$1]}" ;;
    "$CUBRID_DATABASES"/*) printf '%s' "${N_CUBDB[$1]}${p#"$CUBRID_DATABASES"}" ;;
    *) printf '%s' "$p" ;;
  esac
}
rbk_root() { local b=${RBK_PATH:-${N_CUBDB[$1]}}; b=${b%/}; [[ $b == */ha_add_nodes_backup ]] || b+=/ha_add_nodes_backup; printf '%s' "$b"; }
all_names() { printf '%s ' "$L" "${EX_HOST[@]}" "${NEW_HOST[@]}"; }

# earlier_busy <host>: a command that an earlier job stopped without an answer (its lost_actions) still runs there
# (for example a backupdb after a time limit): refused, so two of them do not run at once
# sa_check <host> <running databases>... (M11): a utility in stand-alone mode on a database this job stops, restores or
# starts again there (the HA databases, and those that run) refuses the job (sa_utility_running, the list in JOB)
SA_L_SERVERS=""
sa_check() {
  local h=$1 dbs line list=""
  shift
  dbs=$(printf '%s\n' "${D[@]}" "$@" | grep -v '^$' | sort -u | tr '\n' ' ')
  [ -n "${dbs// /}" ] || return 0
  on_node "$h" 60 0 sa_utils $dbs || { log "$h: the stand-alone utilities could not be listed: $(call_why)"; return 0; }
  while read -r w db pid rest; do [ "$w" = SA ] && list+="${list:+; }$h: $db (pid $pid: $rest)"; done <<< "$OUT"
  [ -z "$list" ] && return 0
  JOB[sa_utilities]+="${JOB[sa_utilities]:+; }$list"; job_write
  fail sa_utility_running "a utility runs in stand-alone mode on a database this job stops or starts: $list"
  return 1
}
earlier_busy() {
  local h=$1 d st la e eh act rest av=() list=()
  for d in "${JOB_DIR%/*}"/*/; do
    d=${d%/}
    [ "$d" = "$JOB_DIR" ] && continue
    [ -f "$d/job" ] || continue
    la=$(sed -n 's/^lost_actions=//p' "$d/job"); [ -n "$la" ] || continue
    st=$(sed -n 's/^status=//p' "$d/job")
    case $st in success|rolled_back) continue ;; esac
    IFS=';' read -ra list <<< "$la"
    for e in "${list[@]}"; do
      read -r eh act rest <<< "$e"
      [ "$eh" = "$h" ] || continue
      read -ra av <<< "$rest"
      on_node "$h" 60 0 busy "$act" "${av[@]}"
      # row 128: no answer is not "it no longer runs"
      if [ "$NO_RESULT" = 1 ] || [ "$TIMED_OUT" = 1 ]; then
        fail precheck_failed "$h: cannot check whether $act from the stopped job ${d##*/} still runs there: $(call_why)"
        return 1
      fi
      if [ "$RC" -ne 0 ]; then
        fail earlier_command_running "$h: $act from the stopped job ${d##*/} still runs there: $(printf '%s\n' "$OUT" | grep '^BUSY' | head -1 | cut -c6-200)"
        return 1
      fi
    done
  done
  return 0
}

# stale_copies <host> <role>: what an earlier node of a name being added left on <host>: its log copy folder
# <copy base>/<db>_<new slave> and its applied position (the db_ha_apply_info row of that folder), which stays in the
# database without the folder. The master's applylogdb would read the new node's log from that old position, end at
# once, and fail the master's start; on a slave or replica the same happens to that node. Every node is checked (this
# server and the existing nodes); the findings go to OLDREC, one entry per node, database and name:
# "host<TAB>role<TAB>db<TAB>name<TAB>folder<TAB>folder there 0|1<TAB>row's path or empty<TAB>processes on it". The
# job removes them before the backup (old_records_*) once the run confirms it. 1 only when a node cannot be read
OLDREC=() OLDREC_PROCS=() OLDREC_DBS=()
stale_copies() {
  local h=$1 role=$2 x db p=() ln dir lg n rowp
  local -A d_there=() d_procs=() d_row=()
  for x in "${NEW_SLAVES[@]}"; do for db in "${D[@]}"; do p+=("${N_COPYBASE[$h]}/${db}_$x"); done; done
  [ ${#p[@]} -eq 0 ] && return 0
  on_node "$h" 60 0 old_copies check "${p[@]}" || { fail precheck_failed "$h: cannot check the log copy folders: $(call_why)"; return 1; }
  while IFS= read -r ln; do
    case $ln in
      "OLD "*) read -r _ x dir lg n <<< "$ln"; d_there[$x]=$dir; d_procs[$x]=$n ;;
      "PROC "*) OLDREC_PROCS+=("$h"$'\t'"${ln#PROC }") ;;
    esac
  done <<< "$OUT"
  for db in "${D[@]}"; do
    p=(); for x in "${NEW_SLAVES[@]}"; do p+=("${N_COPYBASE[$h]}/${db}_$x"); done
    on_node "$h" 300 0 apply_rows "$db" "${p[@]}" || { fail precheck_failed "$h: cannot read the applied positions of $db: $(call_why)"; return 1; }
    if [[ $OUT == *UNKNOWN* ]]; then
      fail precheck_failed "$h: cannot read the applied positions of $db: $(printf '%s\n' "$OUT" | grep -m1 '^UNKNOWN' | cut -c9-300)"; return 1
    fi
    # NOHA: HA is not on for that database there (a single server that becomes the master): no applied positions
    printf '%s\n' "$OUT" | grep -q '^NOHA ' && log "$h: $db is not in HA there: no applied positions to check"
    # "ROW <folder> <path the row keeps>": the SQL names the row's own path (the real one when a link was resolved)
    while read -r _ x rowp; do d_row[$x]=${rowp:-$x}; done < <(printf '%s\n' "$OUT" | awk '$1 == "ROW"')
    for x in "${NEW_SLAVES[@]}"; do
      ln="${N_COPYBASE[$h]}/${db}_$x"
      [ "${d_there[$ln]:-0}" = 1 ] || [ -n "${d_row[$ln]:-}" ] || [ "${d_procs[$ln]:-0}" != 0 ] || continue
      # fields joined by US (0x1f): not a whitespace of IFS, so an empty field (no row) stays a field when read
      OLDREC+=("$h"$'\x1f'"$role"$'\x1f'"$db"$'\x1f'"$x"$'\x1f'"$ln"$'\x1f'"${d_there[$ln]:-0}"$'\x1f'"${d_row[$ln]:-}"$'\x1f'"${d_procs[$ln]:-0}")
    done
  done
  return 0
}

# stale_report: after every node was checked. Nothing found: nothing to do. Found: the plan lists it (old_records)
# and the run removes it before the backup once confirmed (--confirm-old-records-removal). A copylogdb or applylogdb
# that still runs on such a folder refuses the job: the node still has the earlier node in its running HA lists, and
# whatever is removed comes back at once (applylogdb writes its row again)
stale_report() {
  local e h role db x dir there rowp procs recs="" busy=""
  OLDREC_DBS=()
  [ ${#OLDREC[@]} -eq 0 ] && return 0
  for e in "${OLDREC[@]}"; do
    IFS=$'\x1f' read -r h role db x dir there rowp procs <<< "$e"
    recs+="$h:$role:$db:$x:$dir:$there:$rowp:$procs;"
    [ -n "$rowp" ] && [[ " ${OLDREC_DBS[*]} " != *" $db "* ]] && OLDREC_DBS+=("$db")
    [ "$procs" != 0 ] && busy+="${busy:+, }$h ($role): $dir"
  done
  JOB[old_records]=$recs
  log "an earlier node of the same name left on the nodes: $recs"
  if [ -n "$busy" ]; then
    STALE_ACTION="On each node named, heartbeat still runs the replication of the earlier node: stop it as the manual's steps for removing a slave say: cubrid heartbeat repl stop <that node> on the node while the node is still in its ha_node_list (repl stop refuses a node that is no longer listed there: if it was taken out already, put it back first), then take it out of ha_node_list and run cubrid heartbeat reload. Then run again; this job removes the folders and applied positions that are left"
    fail old_records_in_use "replication of an earlier node with the same name still runs on its log copy folder: $busy ($(one_line "$(printf '%s\n' "${OLDREC_PROCS[@]}" | awk -F'\t' '{ split($2, a, " "); printf "%s: pid %s", $1, a[2]; $1 = ""; sub(/^[ \t]*[^ ]+ [^ ]+ /, "", $0); print " " $0 }')" | cut -c1-400))"
    return 1
  fi
  return 0
}

# node_login_check <host>: the shell first, then $CUBRID, then the node script (missing, other version, changed,
# loosely owned), each with its own error code
node_login_check() {
  local h=$1 out rc
  ssh_alive "$h" || { fail connection_lost "$h: no connection (the manager's login to it is gone)"; return 1; }
  out=$(ssh60 "$h" true </dev/null); rc=$?
  if [ $rc -ne 0 ]; then
    case $out in
      # the node's nologin wording may be translated: its exit status 1 for "true" says the same
      *"currently not available"*) fail account_no_shell "$h: the account's login shell does not allow a login ($(one_line "$out"))" ;;
      *) if [ $rc -eq 1 ]; then fail account_no_shell "$h: the account's login shell does not run commands (exit 1: $(one_line "$out" | tail -c 200))"
         elif [ $rc -eq 126 ] || [ $rc -eq 127 ]; then fail remote_shell_failed "$h: the account's login shell cannot run a command ($rc)"
         elif [ $rc -eq 124 ]; then fail no_answer "$h: no answer from a test login in 60 s"
         elif [ $rc -eq 255 ] && ! ssh_alive "$h"; then fail connection_lost "$h: the connection broke"
         else fail ssh_failed "$h: $(o=$(one_line "$out" | tail -c 200); printf '%s' "${o:-no output, exit $rc}")"
         fi ;;
    esac
    return 1
  fi
  if ! discover_cubrid "$h"; then
    case ${DISC_RC:-0} in
      124) fail no_answer "$h: $OUT" ;;
      255) fail ssh_failed "$h: $OUT" ;;
      *) fail cubrid_not_found "$h: CUBRID was not found for this account ($(one_line "$OUT"))" ;;
    esac
    return 1
  fi
  # the node script is checked before it runs (its own report could be made up): hash, version line and the
  # owner and mode of the file, of every folder above it (real path) and of the folder that holds a link to it
  local v f="${N_CUBRID[$h]}/share/scripts/ha/ha_task.sh"
  v=$(ssh60 "$h" 'sh -s' <<READ
f='$f'
[ -f "\$f" ] || { echo "@@MISSING"; exit 0; }
r=\$(readlink -f "\$f")
echo "SCRIPT_VERSION=\$(sed -n 's/^SCRIPT_VERSION=//p' "\$r" | head -1)"
echo "SELF_SHA256=\$(sha256sum "\$r" | cut -d' ' -f1)"
echo "CUBRID_VERSION=\$(LD_LIBRARY_PATH='${N_CUBRID[$h]}/lib' '${N_CUBRID[$h]}/bin/cubrid_rel' 2>/dev/null </dev/null | grep -m1 CUBRID | sed -n 's/.*(\([0-9][0-9.]*\)[-)].*/\1/p')"
echo "ME_UID=\$(id -u)"
o=\$(stat -c %u "\$r"); on=\$(getent passwd "\$o" | cut -d: -f1); g=\$(getent passwd "\$o" | cut -d: -f4)
[ -n "\$on" ] && [ -n "\$g" ] && getent group "\$g" >/dev/null || echo "GETENT_FAILED=1"
echo "OWNER_GID=\$g"
echo "GROUP_OTHERS=\$( { getent group "\$g" | cut -d: -f4 | tr ',' '\n' | grep -vx "\$on"; getent passwd | awk -F: -v g="\$g" -v o="\$o" '\$4 == g && \$3 != o { print \$1 }'; } | sed '/^\$/d' | sort -u | tr '\n' ' ')"
for p0 in "\$r" "\$f"; do
  p=\$p0
  while :; do echo "PERM \$(stat -c '%u %g %a' "\$p" 2>/dev/null) \$p"; [ "\$p" = / ] && break; p=\$(dirname "\$p"); done
done
READ
)
  if [[ $v == *"@@MISSING"* ]]; then
    fail node_script_missing "$h: $f is missing"; return 1
  fi
  local sv sh sv_l
  sv=$(kv "$v" SCRIPT_VERSION); sh=$(kv "$v" SELF_SHA256)
  N_SCRIPT_VERSION[$h]=$sv
  sv_l=$(sed -n 's/^SCRIPT_VERSION=//p' "$NODE_SCRIPT_L" | head -1)
  [ -n "$sh" ] || { fail ssh_failed "$h: cannot read the node script ($(one_line "$v" | tail -c 200))"; return 1; }
  # the CUBRID build first (a different build has a different node script); then the hash alone decides
  local cv
  cv=$(kv "$v" CUBRID_VERSION)
  if [ -n "$cv" ] && [ "$cv" != "$VERSION" ]; then fail version_mismatch "$h: CUBRID $cv, this server $VERSION"; return 1; fi
  if [ "$sh" != "$NODE_SHA" ]; then
    fail node_script_tampered "$h: its node script differs from this server's (sha256 $sh, node script version ${sv:-unknown} there, ${sv_l:-unknown} here)"
    return 1
  fi
  # owned by the account or root; no other write; group write only when the group is the script owner's primary
  # group with nobody else in it (getent sees the local accounts and what the name service lists)
  local uid gid mode path bad="" muid og others
  muid=$(kv "$v" ME_UID); og=$(kv "$v" OWNER_GID); others=$(kv "$v" GROUP_OTHERS)
  [ "$(kv "$v" GETENT_FAILED)" = 1 ] && bad+="the owner or group of the node script cannot be looked up there (getent); "
  while read -r _ uid gid mode path; do
    [ -n "$path" ] || continue
    if [ "$uid" != "$muid" ] && [ "$uid" != 0 ]; then bad+="$path is owned by uid $uid; "; continue; fi
    (( 8#${mode: -1} & 2 )) && { bad+="$path is writable by others (chmod o-w $path); "; continue; }
    if (( 8#${mode: -2:1} & 2 )); then
      if [ "$gid" != "$og" ] || [ -n "${others// /}" ]; then bad+="$path is writable by its group (chmod g-w $path); "; fi
    fi
  done < <(printf '%s\n' "$v" | grep '^PERM ' | sort -u)
  [ -z "$bad" ] || { fail node_script_unsafe "$h: others can change the node script: $bad"; return 1; }
  return 0
}

st_node_check() {   # st_node_check <host> <existing|new> <role>
  local h=$1 kind=$2 role=$3 db
  if [ "${NODE_LOCAL[$h]:-0}" != 1 ]; then node_login_check "$h" || return 1; earlier_busy "$h" || return 1; fi
  if ! on_node "$h" 60 0 info; then
    # row 129 (M33): the cause from the call itself (no "cm_ssh:" line is made anywhere): no answer in time, the host
    # gone, an ssh failure, or the node script's own error
    local code=precheck_failed
    if [ "$TIMED_OUT" = 1 ] || [ "$UNSENT_NO_ANSWER" = 1 ]; then code=no_answer
    elif [ "$CONN_LOST" = 1 ]; then code=unreachable
    elif [ "$NO_RESULT" = 1 ]; then code=ssh_failed
    fi
    fail "$code" "$h: $(call_why)"
    return 1
  fi
  NODE_INFO[$h]=$OUT
  [ -z "$(kv "$OUT" SERVERS_ERROR)" ] || { fail precheck_failed "$h: cannot read which databases run there (cubrid server status: $(kv "$OUT" SERVERS_ERROR))"; return 1; }
  local ni=$OUT
  sa_check "$h" $(kv "$ni" SERVERS) || return 1
  OUT=$ni
  [ "$(kv "$OUT" HOSTNAME)" = "$h" ] || { fail precheck_failed "$h: its host name is $(kv "$OUT" HOSTNAME); the HA node name must be the same"; return 1; }
  [ -n "$(kv "$OUT" CUBRID)" ] || { fail cubrid_not_found "$h: CUBRID was not found for this account"; return 1; }
  [ "$(kv "$OUT" VERSION)" = "$VERSION" ] || { fail version_mismatch "$h: CUBRID $(kv "$OUT" VERSION), this server $VERSION"; return 1; }
  N_CUBDB[$h]=$(kv "$OUT" CUBRID_DATABASES)
  N_MASTER[$h]=$(kv "$OUT" CUB_MASTER)
  compare_env "$h"
  [ "$kind" = existing ] && compare_ha_params "$h"
  # the replication log folder as it takes effect there: an existing node's setting (unset: $CUBRID_DATABASES), the
  # one the job writes on a new node (--repl-log-home, or this server's)
  local cb
  if [ "$kind" = existing ]; then
    cb=$(kv "$OUT" HA_COPY_LOG_BASE)
    [ -z "$cb" ] && [ "$(kv "$OUT" CUBRID_DATABASES_GIVEN)" = no ] && cb=.
    cb=${cb:-${N_CUBDB[$h]}}
  else cb=${REPL_HOME:-${N_COPYBASE[$L]}}
  fi
  env_match "$h" "$cb"
  local servers
  servers=$(kv "$OUT" SERVERS)
  if [ "$kind" = existing ]; then
    local info=${NODE_INFO[$h]}
    [ "$(kv "$info" HA_NODE_LIST)" = "$NODE_LIST" ] || { fail precheck_failed "$h: ha_node_list is $(kv "$info" HA_NODE_LIST), this server has $NODE_LIST (they must be the same, in the same order)"; return 1; }
    [ "$(kv "$info" HA_REPLICA_LIST)" = "$REPLICA_LIST" ] || { fail precheck_failed "$h: ha_replica_list is $(kv "$info" HA_REPLICA_LIST), this server has $REPLICA_LIST"; return 1; }
    # N06.F57, A03.F54: changemode is asked database by database (up to 20 s each), so many databases can run out of time
    on_node "$h" 120 0 mode "${D[@]}" || { fail precheck_failed "$h: cannot read the HA mode of ${D[*]}: $(call_why)$([ "$TIMED_OUT" = 1 ] && echo " (changemode is asked for each of the ${#D[@]} databases, up to 20 s each)")"; return 1; }
    for db in "${D[@]}"; do
      if [ "$h" = "$MASTER_HOST" ]; then
        mode_is "$OUT" "$db" active || { fail master_not_active "$h: $db is not the active master ($(printf '%s\n' "$OUT" | grep "^$db "))"; return 1; }
      else
        mode_is "$OUT" "$db" standby || { fail precheck_failed "$h: $db is not standby ($(printf '%s\n' "$OUT" | grep "^$db "))"; return 1; }
      fi
    done
    N_COPYBASE[$h]=$(kv "$info" HA_COPY_LOG_BASE); N_COPYBASE[$h]=${N_COPYBASE[$h]:-${N_CUBDB[$h]}}
    [ "$PARTIAL" = 1 ] || stale_copies "$h" "${EX_ROLE[$(for k in "${!EX_HOST[@]}"; do [ "${EX_HOST[$k]}" = "$h" ] && echo "$k"; done)]}" || return 1
    [ "$ACTION" = run ] && ha_before_note "$h"
  else
    # a new node must not be in an HA setup (another group would lose this node)
    local ham hnl hrl hb ham_on ni=${NODE_INFO[$h]}
    ham=$(kv "$ni" HA_MODE); hnl=$(kv "$ni" HA_NODE_LIST); hrl=$(kv "$ni" HA_REPLICA_LIST); hb=$(kv "$ni" HEARTBEAT)
    case ${ham,,} in on|yes|replica) ham_on=1 ;; *) ham_on=0 ;; esac
    [ "$hb" = unknown ] && { fail precheck_failed "$h: cubrid heartbeat status did not answer in 30 s: whether HA runs there is unknown"; return 1; }
    if [ "$ham_on" = 1 ] || [ -n "$hnl" ] || [ -n "$hrl" ] || [ "$hb" = yes ]; then
      fail new_node_in_ha "$h: already set up for HA (ha_mode=${ham:-off}, ha_node_list=${hnl:-none}, ha_replica_list=${hrl:-none}, heartbeat running: $hb); a new node has to be a server without HA settings"
      return 1
    fi
    # once HA is on, an ha_mode in the node's own section of cubrid_ha.conf wins over [common], which the job sets
    [ -z "$(kv "$ni" HA_HOST_MODE)" ] || { fail precheck_failed "$h: cubrid_ha.conf sets ha_mode in the section of that host ([%<host>|...]), which wins over [common] once HA is on; the job sets ha_mode in [common] only: move it to [common] or remove it there first"; return 1; }
    for db in "${D[@]}"; do
      [[ " $servers " != *" $db "* ]] || { fail slave_db_running "$h: database $db is running there; stop it first"; return 1; }
    done
    # other databases of the node stay single: [@db] ha_mode=off; the running ones restart with the HA start
    local x reg=""
    N_OTHERS_UP[$h]=""
    for x in $servers; do [[ " ${D[*]} " == *" $x "* ]] || N_OTHERS_UP[$h]+="$x "; done
    for x in $(kv "${NODE_INFO[$h]}" DBTXT); do [[ " ${D[*]} " == *" $x "* ]] || reg+="$x "; done
    N_OTHERS_REG[$h]=$reg
    N_HOME[$h]=${REPL_HOME:-${N_COPYBASE[$L]}}
    N_COPYBASE[$h]=${N_HOME[$h]}
    # restoreslave -s slave|replica keeps the source's applied position of the master's log only when its
    # copied_log_path is the new node's <real path of the log copy folder>/<db>_<master>; any other path deletes it
    # and the new node would have no position to apply from
    if [ "$SRC_STATE" != master ]; then
      local mine theirs
      mine=$(readlink -m "${N_COPYBASE[$L]}")
      on_node "$h" 30 0 realpath "${N_HOME[$h]}" || { fail precheck_failed "$h: cannot read the real path of ${N_HOME[$h]}: $(call_why)"; return 1; }
      theirs=$(printf '%s\n' "$OUT" | sed -n "s|^REAL ${N_HOME[$h]} ||p" | head -1)
      if [ "$theirs" != "$mine" ]; then
        fail copy_log_path_mismatch "$h: its replication log folder would be ${theirs:-${N_HOME[$h]}} (real path), this server $L (the backup source) has $mine; they must be the same, or the applied position in the backup is lost on the restore"
        return 1
      fi
    fi
    # paths on this node: under its own $CUBRID_DATABASES when the master's are under the master's
    for db in "${D[@]}"; do
      NV[$h/$db]=$(node_path "$h" "${DB_VOL[$db]}")
      NLG[$h/$db]=$(node_path "$h" "${DB_LOG[$db]}")
      NLOB[$h/$db]=""
      [ -n "${DB_LOB[$db]}" ] && NLOB[$h/$db]="file:$(node_path "$h" "${DB_LOB[$db]#file:}")"
    done
    # S12 moves the volume and log folders aside as a whole: each has to be a folder of this database only
    local p q e other
    for db in "${D[@]}"; do
      for p in "${NV[$h/$db]}" "${NLG[$h/$db]}"; do
        for q in "${N_CUBDB[$h]}" "${N_HOME[$h]}"; do
          if [ "$p" = "$q" ] || [[ $q/ == "$p"/* ]]; then
            fail db_path_conflict "$h: the folder of $db would be $p, which is or holds $q; it needs a folder of its own (give the database a folder of its own on $L)"
            return 1
          fi
        done
        for e in $(kv "${NODE_INFO[$h]}" DBPATHS); do
          other=${e%%:*}
          [[ " ${D[*]} " == *" $other "* ]] && continue
          for q in $(e=${e#*:}; printf '%s %s' "${e%%:*}" "${e#*:}"); do
            if [ "$p" = "$q" ] || [[ $q/ == "$p"/* ]] || [[ $p/ == "$q"/* ]]; then
              fail db_path_conflict "$h: the folder of $db would be $p, which overlaps $q of database $other there"
              return 1
            fi
          done
        done
      done
    done
  fi
  return 0
}

# ------------------------------------------------ S3 preflight: what the later steps write is tried first

# each failure also goes to the job folder as "node<TAB>path<TAB>reason<TAB>detail" (preflight_failures in the status;
# reason: not_writable, no_room, cannot_create, transfer_failed) so the screen does not have to parse the message
# node_checks: "node<TAB>code<TAB>message<TAB>action" per node (the manager writes the login results, S2 replaces
# the node's row)
nc_set() {   # nc_set <node> <code> <message>
  local f="$JOB_DIR/node_checks" tmp="$JOB_DIR/node_checks.tmp" line
  line="$1"$'\t'"$2"$'\t'"$(one_line "$3")"$'\t'"$(action_for "$2")"
  { [ -f "$f" ] && awk -F'\t' -v n="$1" '$1 != n' "$f"; printf '%s\n' "$line"; } > "$tmp" && mv -f "$tmp" "$f" && status_json_write "$JOB_DIR"
}

pf_note() { printf '%s\t%s\t%s\t%s\n' "$1" "$2" "$3" "$(one_line "$4")" >> "$JOB_DIR/preflight_failures" && status_json_write "$JOB_DIR"; }

# pf_ports <new node> (U07): the HA ports between the nodes before anything changes. TCP cubrid_port_id from the new
# node to the master (its cub_master answers) and from every existing node to the new node (a short listener there, or
# its own cub_master); UDP ha_port_id from every existing node to the new node (the listener keeps what came). UDP
# from the new node to the existing nodes cannot be tried (their cub_master holds the port): a warning, as is a check
# that could not be made. Blocked: port_blocked (JOB port_blocked "<from> -> <to> <proto> <port>; ...").
# The listener ends by itself after 90 s; one that could not be stopped is listed in listener_left
pf_ports() {
  local h=$1 tp up tag x out lst blocked="" nc="" got="" udp_to=- lt
  tp=$(kv "${NODE_INFO[$h]}" CUBRID_PORT_ID); tp=${tp:-1523}; up=$HA_PORT_ID
  tag="$TAG.$(epoch)"
  on_node "$h" 30 0 port_probe "$MASTER_HOST" "$tp" - "$tag-$h"
  case $OUT in
    *"TCP ok"*) ;;
    *"TCP fail"*) blocked+="$h -> $MASTER_HOST TCP $tp ($(printf '%s\n' "$OUT" | sed -n 's/^TCP fail //p' | head -1 | cut -c1-120)); " ;;
    *) nc+="$h -> $MASTER_HOST TCP $tp ($(call_why)); " ;;
  esac
  on_node "$h" 30 0 port_listen "$tag" "$tp" "$up" 90; lst=$OUT
  if [[ $lst == *"LISTEN "* ]]; then udp_to=$up
  else nc+="the existing nodes -> $h UDP $up ($(printf '%s\n' "$lst" | sed -n 's/^LISTEN_NONE //p' | head -1)); "
  fi
  for x in $(existing_order); do
    on_node "$x" 30 0 port_probe "$h" "$tp" "$udp_to" "$tag-$x"
    case $OUT in
      *"TCP ok"*) ;;
      *"TCP fail"*) blocked+="$x -> $h TCP $tp ($(printf '%s\n' "$OUT" | sed -n 's/^TCP fail //p' | head -1 | cut -c1-120)); " ;;
      *) nc+="$x -> $h TCP $tp ($(call_why)); " ;;
    esac
  done
  if [[ $lst == *"LISTEN "* ]]; then
    sleep 1
    if on_node "$h" 30 0 port_listen_end "$tag" && [[ $OUT == *"STOPPED yes"* ]]; then got=$OUT
    else
      got=$OUT; lt="$h:$CUBRID/tmp/ha_port_listen.$tag (pid $(printf '%s\n' "$lst" | sed -n 's/^LISTEN //p'), ends by itself after 90 s)"
      JOB[listener_left]+="${JOB[listener_left]:+; }$lt"; job_write
      warn port_listener_left "$h" "the port test listener on $h could not be stopped: $lt"
    fi
    for x in $(existing_order); do
      [[ $got == *"GOT $tag-$x"* ]] || blocked+="$x -> $h UDP $up (nothing arrived); "
    done
  fi
  nc+="$h -> the existing nodes UDP $up (their cub_master holds the port); "
  warn ports_not_checked "$h" "$h: HA ports not checked: ${nc%; }"
  if [ -n "$blocked" ]; then
    JOB[port_blocked]+="${JOB[port_blocked]:+; }${blocked%; }"; job_write
    pf_note "$h" "ports" port_blocked "${blocked%; }"
    fail port_blocked "$h: HA ports between the nodes do not get through: ${blocked%; }"
    return 1
  fi
  return 0
}

st_preflight() {   # <host>: L tries its backup folder; a new node its receiving folder (a small transfer),
                   # the folders the restore writes to and the replication log folder
  local h=$1 db need=0 p r bad=0 path anc st
  if [ "$h" = "$L" ]; then
    earlier_busy "$L" || return 1
    sa_check "$L" $SA_L_SERVERS || return 1
    # this server too, then one refusal with the findings of every node (the existing nodes were checked in S2)
    if [ "$PARTIAL" = 0 ]; then
      stale_copies "$L" "$LOCAL_STATE" || return 1
      stale_report || return 1
    fi
    on_node "$L" 30 0 writable "$BK_PATH" || { fail precheck_failed "cannot check whether $BK_PATH is writable: $(call_why)"; return 1; }
    if [[ $OUT != OK* ]]; then
      read -r _ path anc <<< "$OUT"
      pf_note "$L" "$BK_PATH" not_writable "${anc:-$OUT} is not writable"
      fail not_writable "cannot write $BK_PATH ($(one_line "$OUT"))"
      return 1
    fi
    return 0
  fi
  # the new node connects to the master's cub_master with its own cubrid_port_id (copylogdb, S14)
  local mp np
  mp=$(conf_get "$CUBRID/conf/cubrid.conf" "[common]" cubrid_port_id); np=$(kv "${NODE_INFO[$h]}" CUBRID_PORT_ID)
  if [ "${np:-1523}" != "${mp:-1523}" ]; then
    pf_note "$h" "$(kv "${NODE_INFO[$h]}" CUBRID)/conf/cubrid.conf" port_mismatch "cubrid_port_id ${np:-1523}, $L has ${mp:-1523}"
    fail port_mismatch "$h: cubrid_port_id is ${np:-1523}, $L has ${mp:-1523}; they must be the same"
    return 1
  fi
  [ "$PARTIAL" = 1 ] || pf_ports "$h" || return 1
  r=$(rbk_root "$h")
  local paths=() x
  for x in "$r" "${N_HOME[$h]}" $(for db in "${D[@]}"; do printf '%s %s ' "${NV[$h/$db]}" "${NLG[$h/$db]}"; done); do
    [[ " ${paths[*]} " == *" $x "* ]] || paths+=("$x")
  done
  on_node "$h" 30 0 writable "${paths[@]}" || { fail precheck_failed "$h: cannot check the folders the restore writes: $(call_why)"; return 1; }
  local wout=$OUT
  while read -r st path anc; do
    [ "$st" = NO ] || continue
    pf_note "$h" "$path" not_writable "$anc is not writable"
    bad=1
  done <<< "$wout"
  if [ $bad = 1 ]; then
    fail not_writable "$h cannot write: $(printf '%s\n' "$wout" | awk '$1 == "NO" { printf "%s (%s is not writable) ", $2, $3 }')"
    return 1
  fi
  # room (U08): what lands on each filesystem of the node: the backup in r, each database restored (about its volume
  # folder's size here) in its volume and log folders, and the copy of the master's active log in the replication log
  # folder. Folders on one filesystem add up (the backup and the restored database are there together until S21)
  local -A fs_need=() fs_free=() fs_what=()
  pf_room_add() {   # <path> <bytes> <what>
    local f m
    read -r f m <<< "$(printf '%s\n' "$wout" | awk -v p="$1" '$1 == "OK" && $2 == p { print $3, $4; exit }')"
    [ -n "$m" ] || return 0
    fs_need[$m]=$(( ${fs_need[$m]:-0} + $2 )); fs_free[$m]=$f; fs_what[$m]+="${fs_what[$m]:+, }$3"
  }
  pf_room_add "$r" "${JOB[backup_bytes]:-0}" "the backup"
  local lg=0
  for db in "${D[@]}"; do
    pf_room_add "${NV[$h/$db]}" "${DB_BYTES[$db]:-0}" "$db restored"
    lg=$(stat -c %s "${DB_LOG[$db]}/${db}_lgat" 2>/dev/null || echo 0)
    pf_room_add "${N_HOME[$h]}" "$lg" "the copy of $db's active log"
  done
  local pst ppath pfree pmnt
  while read -r pst ppath pfree pmnt; do
    [ "$pst" = OK ] && PF_PATHS+=("$h"$'\t'"$ppath"$'\t'true$'\t'"$pfree"$'\t'"${fs_need[$pmnt]:-0}")
  done <<< "$wout"
  local m roomb=""
  for m in "${!fs_need[@]}"; do
    [ "${fs_free[$m]:-0}" -gt "${fs_need[$m]}" ] || roomb+="$m: ${fs_free[$m]:-0} bytes free, about ${fs_need[$m]} needed (${fs_what[$m]}); "
  done
  if [ -n "$roomb" ]; then
    pf_note "$h" "$r" no_room "${roomb%; }"
    fail no_room "$h: not enough room: ${roomb%; }"
    return 1
  fi
  # a small transfer into a folder of its own, removed again
  local t="$r/$TAG.preflight" made=0
  on_node "$h" 30 0 exists "$r" || { fail precheck_failed "$h: cannot check whether $r exists: $(call_why)"; return 1; }
  [[ $OUT == *"MISSING"* ]] && made=1
  if ! on_node "$h" 30 0 mkdir "$t"; then
    pf_note "$h" "$t" cannot_create "$OUT"
    fail transfer_failed "$h: cannot create $t"
    return 1
  fi
  local tf="$JOB_DIR/transfer-test"
  head -c 65536 /dev/urandom > "$tf" 2>/dev/null || : > "$tf"
  send_file "$h" "$tf" "$t/transfer-test"
  local prc=$? pout=$OUT
  rm -f "$tf"
  local rmok=1 rmwhy=""
  on_node "$h" 30 0 remove "$t" || { rmok=0; rmwhy=$(call_why); }
  [ $made = 1 ] && on_node "$h" 30 0 rmdir_empty "$r"
  [ "$prc" = 130 ] && { fail cancelled "cancelled during the test transfer to $h"; return 1; }
  if [ "$prc" -ne 0 ]; then
    pf_note "$h" "$t" transfer_failed "$(one_line "$pout")"
    fail transfer_failed "$h: a test transfer failed: $(one_line "$pout")"
    return 1
  fi
  # the test folder is no change of the job's (no undo): it must not stay behind
  [ $rmok = 1 ] || { fail precheck_failed "$h: cannot remove the test folder $t (remove it by hand): $rmwhy"; return 1; }
  return 0
}

# ------------------------------------------------ lists after the job

final_node_list() { local l=$NODE_LIST x; for x in "${NEW_SLAVES[@]}"; do l+=":$x"; done; printf '%s' "$l"; }
final_replica_list() {
  local l=$REPLICA_LIST x
  for x in "${NEW_REPLICAS[@]}"; do
    if [ -z "$l" ]; then l="$(list_group "$NODE_LIST")@$x"; else l+=":$x"; fi
  done
  printf '%s' "$l"
}
final_sync() {   # one value per ha_node_list node: the new slaves take the last value
  local s=$SYNC_MODE last x
  [ -n "$s" ] || { printf ''; return; }
  last=${s##*:}
  for x in "${NEW_SLAVES[@]}"; do s+=":$last"; done
  printf '%s' "$s"
}

# service_after <host>: the [service] service= value the node gets (heartbeat unless --no-service-heartbeat); empty: leave it as it is
# (no service= line there: CUBRID's own default applies, the job does not guess it)
service_after() {
  local cur x out=() IFS=,
  cur=$(kv "${NODE_INFO[$1]:-}" SERVICE)
  [ -n "$cur" ] || return 0
  for x in $cur; do x=${x// /}; [ -n "$x" ] && [ "$x" != heartbeat ] && out+=("$x"); done
  [ "$SERVICE_HB" = yes ] && out+=(heartbeat)
  printf '%s' "${out[*]}"
}
service_args() {   # service_args <host>: the conf_edit entry when the value changes
  local a
  a=$(service_after "$1")
  [ -n "$a" ] && [ "$a" != "$(kv "${NODE_INFO[$1]:-}" SERVICE | tr -d ' ')" ] && printf '%s\n%s\n%s\n' "[service]" service "$a"
}

# ------------------------------------------------ B: promotion to HA master (single server only)

st_convert_stop() {
  local no=$1
  JOB[down_at]=$(epoch); job_write
  undo_add "$no" "$L" server_start "${UP_BEFORE[@]}"
  [ ${#UP_BEFORE[@]} -eq 0 ] && return 0
  log "promotion to HA master: service interruption starts, ${UP_BEFORE[*]} stop"
  on_node "$L" 600 0 server_stop "${UP_BEFORE[@]}" || { fail command_failed "cubrid server stop failed: $(one_line "$OUT")"; return 1; }
}

st_convert_config() {
  local no=$1 s args=()
  undo_add "$no" "$L" undo_file "$CUBRID/conf/cubrid.conf" "$TAG.$no"
  args=("[common]" ha_mode on "[common]" force_remove_log_archives no)
  for s in "${SINGLES[@]}"; do args+=("[@$s]" ha_mode off); done
  mapfile -t -O ${#args[@]} args < <(service_args "$L")
  on_node "$L" 60 0 conf_edit "$CUBRID/conf/cubrid.conf" "$TAG.$no" "${args[@]}" || { fail config_edit_failed "cubrid.conf: $OUT"; return 1; }
  undo_add "$no" "$L" undo_file "$CUBRID/conf/cubrid_ha.conf" "$TAG.$no"
  args=("[common]" ha_port_id "$HA_PORT_ID" "[common]" ha_node_list "$NODE_LIST" "[common]" ha_db_list "$(join_by , "${D[@]}")"
        "[common]" ha_copy_sync_mode sync)
  # an ha_mode in cubrid_ha.conf wins over cubrid.conf's once HA is on (ha_mode_of): set there too
  [ -n "$(conf_get "$CUBRID/conf/cubrid_ha.conf" "[common]" ha_mode)" ] && args+=("[common]" ha_mode on)
  on_node "$L" 60 0 conf_edit "$CUBRID/conf/cubrid_ha.conf" "$TAG.$no" "${args[@]}" || { fail config_edit_failed "cubrid_ha.conf: $OUT"; return 1; }
  undo_add "$no" "$L" undo_file "$CUBRID_DATABASES/databases.txt" "$TAG.$no"
  local db
  for db in "${D[@]}"; do
    on_node "$L" 60 0 dbtxt_put "$TAG.$no" "$db" "${DB_VOL[$db]}" "$L" "${DB_LOG[$db]}" "${DB_LOB[$db]}" || { fail config_edit_failed "databases.txt: $OUT"; return 1; }
    DB_HOSTS[$db]=$L
  done
  # as the engine will take it: cubrid.conf, then cubrid_ha.conf
  [ "$(ha_mode_of)" = on ] || { fail config_edit_failed "cubrid.conf and cubrid_ha.conf did not read back with ha_mode=on (as the engine reads them: $(ha_mode_of))"; return 1; }
  # the names last (cub_master restarts in S6 and reads them)
  hosts_step "$no" "$L" - 0 0 || return 1
}

st_convert_restart() {
  local no=$1
  undo_add "$no" "$L" ha_stop
  on_node "$L" 120 0 master_down || { fail command_failed "cub_master did not stop"; return 1; }
  start_cmd "$L" "$(join_by , "${D[@]}")" ha_start || { fail command_failed "cubrid heartbeat start failed: $(one_line "$OUT")"; return 1; }
}

st_convert_verify() {   # no time limit (D21: waiting_for promoted_active, the boot of the databases here)
  local db waiting=("${D[@]}") still
  wait_set promoted_active "$L"
  while :; do
    # a call without an answer is no "not active yet": it is unknown and asked again (this node is the job's own)
    if on_node "$L" 120 0 mode "${waiting[@]}"; then
      still=()
      for db in "${waiting[@]}"; do mode_is "$OUT" "$db" active || still+=("$db"); done
      waiting=("${still[@]}")
      if [ ${#waiting[@]} -eq 0 ]; then
        wait_clear
        JOB[downtime_sec]=$(( $(epoch) - ${JOB[down_at]} )); job_write
        log "service interruption ends: ${D[*]} active after ${JOB[downtime_sec]} s"
        return 0
      fi
    fi
    cancel_now && { wait_clear; fail cancelled cancelled; return 1; }
    jd_full && { wait_clear; NO_RESULT=0 TIMED_OUT=0; fail command_failed "the wait for ${waiting[*]} to become active here stopped"; return 1; }
    wait_boot "$L" "${waiting[@]}"
    sleep 2
  done
}

st_convert_start_others() {
  local no=$1
  [ ${#OTHERS_UP[@]} -eq 0 ] && { log "no other databases"; return 0; }
  undo_add "$no" "$L" server_stop "${OTHERS_UP[@]}"
  start_cmd "$L" "$(join_by , "${OTHERS_UP[@]}")" server_start "${OTHERS_UP[@]}" || { fail command_failed "cubrid server start (without HA) failed: $(one_line "$OUT")"; return 1; }
  log "running again without HA: ${OTHERS_UP[*]}"
}

# ------------------------------------------------ C: new nodes

st_new_config() {   # <no> <host> <role>
  local no=$1 h=$2 role=$3 cubrid cubdb k v args=() db hosts x
  cubrid=$(kv "${NODE_INFO[$h]}" CUBRID); cubdb=${N_CUBDB[$h]}
  # what HA start takes down comes back once the settings are back: first cub_master (if it ran without HA),
  # then the other databases that ran (the undo log runs backwards, so they are recorded the other way round)
  if [ "$START_HA" = 1 ]; then
    [ -n "${N_OTHERS_UP[$h]// /}" ] && undo_add "$no" "$h" server_start ${N_OTHERS_UP[$h]}
    [ "${N_MASTER[$h]}" = yes ] && undo_add "$no" "$h" master_start
  fi
  undo_add "$no" "$h" undo_file "$cubrid/conf/cubrid.conf" "$TAG.$no"
  if [ "$role" = slave ]; then
    args=("[common]" ha_mode on "[common]" force_remove_log_archives no)
  else
    args=("[common]" ha_mode replica)
  fi
  for x in ${N_OTHERS_REG[$h]}; do args+=("[@$x]" ha_mode off); done
  mapfile -t -O ${#args[@]} args < <(service_args "$h")
  on_node "$h" 60 0 conf_edit "$cubrid/conf/cubrid.conf" "$TAG.$no" "${args[@]}" || { fail config_edit_failed "$h cubrid.conf: $OUT"; return 1; }
  # the HA settings of this server (ha_port_id, ha_apply_max_mem_size, ...) with the final lists, in the same order
  args=()
  while IFS=$'\t' read -r k v; do
    # ha_mode is the node's own (its role); in cubrid_ha.conf it would win over cubrid.conf's (ha_mode_of)
    case $k in ha_node_list|ha_replica_list|ha_db_list|ha_copy_sync_mode|ha_copy_log_base|ha_mode|"") continue ;; esac
    args+=("[common]" "$k" "$v")
  done < <(conf_pairs "$CUBRID/conf/cubrid_ha.conf" "[common]")
  args+=("[common]" ha_node_list "$(final_node_list)" "[common]" ha_db_list "$(join_by , "${D[@]}")")
  # the node's own cubrid_ha.conf has an ha_mode: it gets the role's too
  if [ -n "$(kv "${NODE_INFO[$h]}" HA_CONF_MODE)" ]; then
    if [ "$role" = slave ]; then args+=("[common]" ha_mode on); else args+=("[common]" ha_mode replica); fi
  fi
  [ -n "$(final_replica_list)" ] && args+=("[common]" ha_replica_list "$(final_replica_list)")
  [ -n "$(final_sync)" ] && args+=("[common]" ha_copy_sync_mode "$(final_sync)")
  [ "${N_HOME[$h]}" != "$cubdb" ] && args+=("[common]" ha_copy_log_base "${N_HOME[$h]}")
  undo_add "$no" "$h" undo_file "$cubrid/conf/cubrid_ha.conf" "$TAG.$no"
  on_node "$h" 60 0 conf_edit "$cubrid/conf/cubrid_ha.conf" "$TAG.$no" "${args[@]}" || { fail config_edit_failed "$h cubrid_ha.conf: $OUT"; return 1; }
  # restoreslave computes the copied log path from this folder (realpath): it has to exist before the restore
  on_node "$h" 30 0 exists "${N_HOME[$h]}" || { fail command_failed "$h: cannot check whether ${N_HOME[$h]} exists: $(call_why)"; return 1; }
  if [[ $OUT == *MISSING* ]]; then
    undo_add "$no" "$h" rmdir_empty "${N_HOME[$h]}"
    on_node "$h" 30 0 mkdir "${N_HOME[$h]}" || { fail command_failed "$h: cannot create ${N_HOME[$h]}"; return 1; }
  fi
  undo_add "$no" "$h" undo_file "$cubdb/databases.txt" "$TAG.$no"
  for db in "${D[@]}"; do
    hosts=$(list_hosts "$(final_node_list)"); hosts=${hosts// /:}
    for x in ${DB_HOSTS[$db]//:/ }; do [[ :$hosts: == *":$x:"* || $x = localhost ]] || hosts+=":$x"; done
    on_node "$h" 60 0 dbtxt_put "$TAG.$no" "$db" "${NV[$h/$db]}" "$hosts" "${NLG[$h/$db]}" "${NLOB[$h/$db]}" || { fail config_edit_failed "$h databases.txt: $OUT"; return 1; }
  done
  # the names before the restore and the first log copy (S13, S14: new processes read them); the new node's
  # cub_master restarts with the HA start (S15), unless HA is not started
  hosts_step "$no" "$h" "$MASTER_HOST" "$([ "$START_HA" = 0 ] && echo 1 || echo 0)" 0 || return 1
  log "$h ($role): ha_node_list=$(final_node_list) ha_replica_list=$(final_replica_list)"
}

declare -A PARENT_RECORDED=()
st_backup() {   # <no> <db>
  local no=$1 db=$2 dir="$BK_PATH/$TAG/$2"
  if [ -z "${PARENT_RECORDED[$L]:-}" ]; then
    undo_add "$no" "$L" rmdir_empty "$BK_PATH"
    undo_add "$no" "$L" remove "$BK_PATH/$TAG"
    PARENT_RECORDED[$L]=1
  fi
  undo_add "$no" "$L" remove "$dir"
  mkdir -p "$BK_PATH/$TAG" && chmod 700 "$BK_PATH/$TAG" || { fail command_failed "cannot create $BK_PATH/$TAG"; return 1; }
  on_node "$L" 21600 0 backup "$db" "$dir" || { fail command_failed "cubrid backupdb $db failed ($RC): $(one_line "$OUT" | tail -c 300)"; return 1; }
}

st_send_backup() {   # <no> <host> <db>
  local no=$1 h=$2 db=$3 src="$BK_PATH/$TAG/$3" dst f
  dst="$(rbk_root "$h")/$TAG/$db"
  if [ -z "${PARENT_RECORDED[$h]:-}" ]; then
    undo_add "$no" "$h" rmdir_empty "${dst%/*/*}"
    undo_add "$no" "$h" remove "${dst%/*}"
    PARENT_RECORDED[$h]=1
  fi
  undo_add "$no" "$h" remove "$dst"
  on_node "$h" 60 0 mkdir "$dst" || { fail transfer_failed "$h: cannot create $dst"; return 1; }
  # row 218: the restore needs the backup information file and a backup volume; one that is not there fails here, not
  # hours later at the restore
  [ -f "${DB_LOG[$db]}/${db}_bkvinf" ] || { fail transfer_failed "$db: the backup information file ${DB_LOG[$db]}/${db}_bkvinf is not there (cubrid backupdb writes it): nothing can be restored from this backup"; return 1; }
  local vols=0
  for f in "$src"/*; do [ -f "$f" ] && [ "$(basename "$f")" != backup.out ] && vols=$((vols + 1)); done
  [ "$vols" -gt 0 ] || { fail transfer_failed "$db: no backup volume in $src"; return 1; }
  for f in "$src"/* "${DB_LOG[$db]}/${db}_bkvinf"; do
    [ -f "$f" ] || continue
    [ "$(basename "$f")" = backup.out ] && continue
    send_file "$h" "$f" "$dst/$(basename "$f")"
    case $? in
      0) ;;
      130) fail cancelled cancelled; return 1 ;;
      *) fail transfer_failed "$h: sending $(basename "$f") failed: $(one_line "$OUT")"; return 1 ;;
    esac
  done
}

declare -A CLEAR_AT_RESTORE=()
st_keep_old() {   # <no> <host> <db>
  local no=$1 h=$2 db=$3 l kind p
  local peers=() x
  for x in $(list_hosts "$(final_node_list)"); do [ "$x" = "$h" ] || peers+=("$x"); done
  # what keep_old may move aside is recorded first (moving back is a no-op when nothing was moved)
  local cands=("${NV[$h/$db]}") c
  [ "${NLG[$h/$db]}" = "${NV[$h/$db]}" ] || cands+=("${NLG[$h/$db]}")
  for x in "${peers[@]}"; do cands+=("${N_HOME[$h]}/${db}_$x"); done
  for c in "${cands[@]}"; do undo_add "$no" "$h" move_back "$c" "$c.ha_add_nodes_$TAG"; done
  on_node "$h" 600 0 keep_old "$db" "${peers[@]}"
  local rc=$RC
  while read -r kind p; do
    case $kind in
      MOVED) JOB[kept]+=" $h:$p.ha_add_nodes_$TAG" ;;
      # empty until the restore; the restore's own undo clears what it wrote first (it comes later in the log)
      PARENT) undo_add "$no" "$h" rmdir_empty "$p" ;;
      CREATED) undo_add "$no" "$h" rmdir_empty "$p"; CLEAR_AT_RESTORE[$h/$db]+="created $p"$'\n' ;;
      EMPTY) CLEAR_AT_RESTORE[$h/$db]+="empty $p"$'\n' ;;
    esac
  done <<< "$OUT"
  job_write
  [ "$rc" -eq 0 ] || { fail command_failed "$h: moving the old $db aside failed: $(one_line "$OUT")"; return 1; }
}

st_restore() {   # <no> <host> <db>
  local no=$1 h=$2 db=$3 dst
  dst="$(rbk_root "$h")/$TAG/$db"
  # what restoreslave writes goes into folders keep_old created or found empty: the undo clears just those
  local how p
  while read -r how p; do [ -n "$p" ] && undo_add "$no" "$h" clear "$how" "$p"; done <<< "${CLEAR_AT_RESTORE[$h/$db]:-}"
  on_node "$h" 21600 0 restore "$db" "$dst" "$MASTER_HOST" "$SRC_STATE" \
    || { fail command_failed "$h: cubrid restoreslave $db failed ($RC): $(one_line "$OUT" | tail -c 300)"; return 1; }
  # the backup of the master's database is not kept on the new node once it is restored
  on_node "$h" 600 0 remove "$dst" || log "$h: the received backup $dst could not be removed now ($(one_line "$OUT" | cut -c1-200)); the cleanup step removes it"
  return 0
}

st_first_copylog() {   # <no> <host> <db>
  local no=$1 h=$2 db=$3 dir="${N_HOME[$2]}/$3_$MASTER_HOST"
  undo_add "$no" "$h" remove "$dir"
  if ! on_node "$h" 3600 0 first_copylog "$db" "$MASTER_HOST"; then
    # error -97 (ER_LOG_NOTIN_ARCHIVE): the master no longer has the archive the backup's position is in
    if [[ $OUT == *"unable to find log page"* ]]; then
      fail archive_gone "$h: the master $MASTER_HOST no longer has the archive log $db needs from the backup on: $(one_line "$OUT" | tail -c 200)"
    else
      fail command_failed "$h: copylogdb $db failed ($RC): $(one_line "$OUT" | tail -c 300)"
    fi
    return 1
  fi
}

# ------------------------------------------------ D: HA start on the new nodes

st_new_ha_start() {   # <no> <host> [bg]: bg (full restart) starts heartbeat in the background; the other
  local no=$1 h=$2 others=${N_OTHERS_UP[$2]} bg=${3:-}   # databases run again in full_start_rest
  # the node's other running databases stop (cub_master restarts in HA mode) and run again without HA
  if [ -n "${others// /}" ]; then
    on_node "$h" 600 0 server_stop $others || { fail command_failed "$h: cubrid server stop $others failed: $(one_line "$OUT")"; return 1; }
  fi
  if [ "${N_MASTER[$h]}" = yes ]; then
    on_node "$h" 120 0 master_down || { fail command_failed "$h: cub_master did not stop"; return 1; }
  fi
  # heartbeat start makes a log copy folder for every other ha_node_list node; keep_old moved any old ones aside,
  # so the missing ones are this job's (removed after heartbeat stop: recorded before it)
  local x db dirs=()
  for x in $(list_hosts "$(final_node_list)"); do
    [ "$x" = "$h" ] && continue
    for db in "${D[@]}"; do dirs+=("${N_HOME[$h]}/${db}_$x"); done
  done
  on_node "$h" 60 0 exists "${dirs[@]}" || { fail command_failed "$h: cannot check ${N_HOME[$h]}"; return 1; }
  for x in "${dirs[@]}"; do [[ $OUT == *"MISSING $x"* ]] && undo_add "$no" "$h" remove "$x"; done
  undo_add "$no" "$h" ha_stop
  if [ "$bg" = bg ]; then
    BG_PENDING[$h]="$TAG.$no"
    on_node "$h" 60 0 ha_start_bg "$TAG.$no" || { bg_not_started "$h"; fail command_failed "$h: cubrid heartbeat start could not be started: $(one_line "$OUT" | tail -c 300)"; return 1; }
    return 0
  fi
  start_cmd "$h" "$(join_by , "${D[@]}")" ha_start || { fail command_failed "$h: cubrid heartbeat start failed: $(one_line "$OUT" | tail -c 300)"; return 1; }
  if [ -n "${others// /}" ]; then
    undo_add "$no" "$h" server_stop $others
    start_cmd "$h" "$(join_by , $others)" server_start $others || { fail command_failed "$h: cubrid server start $others (without HA) failed: $(one_line "$OUT")"; return 1; }
  fi
}

st_peer_repl_start() {   # <no> <host>: copies from the other new slaves that heartbeat start did not start
  local no=$1 h=$2 x db missing
  # without its answer every copy would look missing: repl start is not tried on a guess
  on_node "$h" 60 0 hb_status || { fail command_failed "$h: cannot read the heartbeat status: $(call_why)"; return 1; }
  for x in "${NEW_SLAVES[@]}"; do
    [ "$x" = "$h" ] && continue
    missing=0
    for db in "${D[@]}"; do [[ $OUT == *"Copylogdb $db@$x:"* ]] || missing=1; done
    [ $missing = 0 ] && continue
    undo_add "$no" "$h" repl stop "$x"
    on_node "$h" 300 0 repl start "$x" || { fail command_failed "$h: cubrid heartbeat repl start $x failed: $(one_line "$OUT")"; return 1; }
  done
}

# ------------------------------------------------ E: existing nodes learn the new ones

# existing_config <no> <host>: the existing node's files learn the new nodes (names, cubrid_ha.conf, databases.txt).
# Before the new nodes' first log copy: a server of CBRD-28136 or later lets a log replicator in only from a host of
# the ha_node_list / ha_replica_list in its cubrid_ha.conf (read from the file at each connection), so the master has
# to list a new node before that node copies from it. Only the files: the running processes take them later (the
# reload of existing_reload, or the full restart)
st_existing_config() {   # <no> <host>
  local no=$1 h=$2 cubrid cubdb args=() news
  cubrid=$(kv "${NODE_INFO[$h]}" CUBRID); cubdb=${N_CUBDB[$h]:-$CUBRID_DATABASES}
  args=("[common]" ha_node_list "$(final_node_list)")
  [ -n "$(final_replica_list)" ] && args+=("[common]" ha_replica_list "$(final_replica_list)")
  [ -n "$(final_sync)" ] && args+=("[common]" ha_copy_sync_mode "$(final_sync)")
  # full restart: the undo starts the stopped nodes again, after the files below are back (the undo log runs
  # backwards), in the order of the old master first
  [ "$FULL_RESTART" = 1 ] && [ "$h" = "$MASTER_HOST" ] && undo_add "$no" "$MASTER_HOST" group_start "$(join_by , "${D[@]}")" $(fr_specs)
  # in the full restart the undo restarts every node (group_start): no reload into a running heartbeat. Without it,
  # the reload of existing_reload is undone by a reload after the files are back (written here, before the file
  # undos: the undo log runs backwards); a reload when existing_reload did not run yet changes nothing
  [ "$FULL_RESTART" = 1 ] || undo_add "$no" "$h" reload
  # the names first: the reload starts log copies from the new nodes (new processes read cubrid_hosts.conf);
  # cub_master itself keeps running on what it read when it started (restart_pending). The new nodes do not run HA
  # yet at this point (this step comes before their first log copy): the test asks the master (or nothing, on the
  # master itself)
  local peer=-
  [ "$h" != "$MASTER_HOST" ] && peer=$MASTER_HOST
  hosts_step "$no" "$h" "$peer" 1 1 || return 1
  undo_add "$no" "$h" undo_file "$cubrid/conf/cubrid_ha.conf" "$TAG.$no"
  on_node "$h" 60 0 conf_edit "$cubrid/conf/cubrid_ha.conf" "$TAG.$no" "${args[@]}" || { fail config_edit_failed "$h cubrid_ha.conf: $OUT"; return 1; }
  if [ ${#NEW_SLAVES[@]} -ge 1 ]; then
    news=$(join_by , "${NEW_SLAVES[@]}")
    undo_add "$no" "$h" undo_file "$cubdb/databases.txt" "$TAG.$no"
    on_node "$h" 60 0 dbtxt_add_hosts "$TAG.$no" "$news" "${D[@]}" || { fail config_edit_failed "$h databases.txt: $OUT"; return 1; }
  fi
  return 0
}

# existing_reload <no> <host>: without the full restart, the existing node's heartbeat takes the files written by
# existing_config (the place of that step until CBRD-28136: after the new nodes' HA start)
st_existing_reload() {   # <no> <host>
  local no=$1 h=$2
  on_node "$h" 300 0 reload || { fail command_failed "$h: cubrid heartbeat reload failed: $(one_line "$OUT")"; return 1; }
  # the reload result is read from heartbeat status, not from the exit code alone
  # N24.24-F33: a status without an answer is not "the node does not show"
  on_node "$h" 60 0 hb_status
  if [ "$NO_RESULT" = 1 ] || [ "$TIMED_OUT" = 1 ] || [[ $OUT == *"HB_STATUS_TIMEOUT"* ]]; then
    fail command_failed "$h: cannot read the heartbeat status after the reload: $(w=$(call_why); [[ $OUT == *HB_STATUS_TIMEOUT* ]] && w="heartbeat status gave no answer in 30 s there"; printf '%s' "${w:-no output, exit $RC}")"; return 1
  fi
  local x
  for x in "${NEW_HOST[@]}"; do
    [[ $OUT == *"Node $x "* ]] || { fail command_failed "$h: $x does not show in heartbeat status after the reload"; return 1; }
  done
}

st_existing_repl_start() {   # <no> <host>
  local no=$1 h=$2 x db base=${N_COPYBASE[$2]}
  for x in "${NEW_SLAVES[@]}"; do
    local dirs=()
    for db in "${D[@]}"; do dirs+=("$base/${db}_$x"); done
    # which copy folders repl start makes (the undo removes those): not known without the answer
    on_node "$h" 60 0 exists "${dirs[@]}" || { fail command_failed "$h: cannot check the log copy folders: $(call_why)"; return 1; }
    for db in "${D[@]}"; do
      [[ $OUT == *"MISSING $base/${db}_$x"* ]] && undo_add "$no" "$h" remove "$base/${db}_$x"
    done
    undo_add "$no" "$h" repl stop "$x"
    on_node "$h" 300 0 repl start "$x" || { fail command_failed "$h: cubrid heartbeat repl start $x failed: $(one_line "$OUT")"; return 1; }
  done
}

# ------------------------------------------------ E2: full restart (adding to a running HA group, cubrid_hosts)

# Every existing node takes the new host names only when its cub_master starts again. With --confirm-full-restart
# the job stops every node (replicas, slaves, the master last: heartbeat stop, the databases running without HA, the
# broker and the gateway, then cub_master; the manager keeps running on every node) and starts
# them from the old master: the old master in the background (its heartbeat start ends after its process check, but
# alone the node stays to-be-active until a node it has no log copy of starts), the new nodes right after it without
# waiting, then the old master has to become active, then the other existing nodes. The old
# master is never replaced: when it does not become active the job stops there and starts nothing more (another
# node started first would become the master, and its applylogdb lock file would keep the old master's log).
FULL_RESTART=0 FR_NEED=0 FR_REFUSE=""
FR_REASONS=()
declare -A FR_OTHERS=() FR_BROKER=() FR_MANAGER=() FR_GATEWAY=()
fr_existing() { [[ " $(existing_order) " == *" $1 "* ]]; }
# The names are read once by each process (cub_master, and the server too: cubrid_hosts.conf is loaded once per
# process), and a server of CBRD-28136 or later lets a log replicator in only from a host it finds in its HA lists by
# those names. So new names on an existing node always mean the full restart, confirmed in the plan, before the first
# log copy: never without starting HA (FR_REFUSE: the plan refuses that). A single server
# becoming the master restarts with the names anyway (convert_config writes them before convert_restart)
fr_decide() {   # after name_check: FR_NEED when an existing node's cub_master would keep the old names
  local e h
  FR_NEED=0 FR_REASONS=() FR_REFUSE=""
  [ "$LOCAL_STATE" != single ] || return 0
  for e in "${RP_PLAN[@]}"; do
    h=${e%%$'\t'*}
    fr_existing "$h" || continue
    [[ ${e#*$'\t'} == *hosts_added* || ${e#*$'\t'} == *use_user_hosts_changed* ]] || continue
    FR_NEED=1; FR_REASONS+=("$e")
  done
  if [ "$FR_NEED" = 1 ]; then
    local hs="" x
    for x in "${FR_REASONS[@]}"; do hs+="${hs:+, }${x%%$'\t'*}"; done
    if [ "$START_HA" != 1 ]; then
      FR_REFUSE="the existing nodes $hs get new host names: they read them only when they start again, and the new node's first log copy needs the master to know its name; this is done with the full restart of the HA group, which needs HA started"
    else
      FULL_RESTART=1
    fi
  fi
  fr_collect
}
fr_collect() {   # what runs besides HA on each existing node (started again after the HA start)
  local h
  for h in $(existing_order); do fr_collect_one "$h"; done
  return 0
}
fr_collect_one() {   # <host>: from NODE_INFO[host]
  local x hadb h=$1
  hadb=" $(kv "${NODE_INFO[$h]:-}" HA_DB_LIST | tr , ' ') ${D[*]} "
  FR_OTHERS[$h]=""
  for x in $(kv "${NODE_INFO[$h]:-}" SERVERS); do [[ $hadb == *" $x "* ]] || FR_OTHERS[$h]+="$x "; done
  FR_BROKER[$h]=0; [ "$(kv "${NODE_INFO[$h]:-}" BROKER)" = yes ] && FR_BROKER[$h]=1
  FR_MANAGER[$h]=0; [ "$(kv "${NODE_INFO[$h]:-}" MANAGER)" = yes ] && FR_MANAGER[$h]=1
  FR_GATEWAY[$h]=0; [ "$(kv "${NODE_INFO[$h]:-}" GATEWAY)" = yes ] && FR_GATEWAY[$h]=1
}
# fr_refresh <host> (M03): right before its stop, what runs besides HA there is read again, so a broker, gateway or
# other database started since the plan is stopped and started again too (FR_* follow; a read that fails keeps the
# plan's list, logged)
fr_refresh() {
  local h=$1 was
  was=$(fr_spec "$h")
  if on_node "$h" 60 0 info && [ -n "$(kv "$OUT" HOSTNAME)" ] && [ -z "$(kv "$OUT" SERVERS_ERROR)" ]; then
    NODE_INFO[$h]=$OUT; fr_collect_one "$h"
    [ "$(fr_spec "$h")" = "$was" ] || { log "$h: what runs besides HA changed since the plan: $was -> $(fr_spec "$h")"; JOB[fr_changed]+="${JOB[fr_changed]:+ }$h"; job_write; }
  else
    log "$h: what runs besides HA could not be read again before its stop (the plan's list is used): $(call_why)"
  fi
}
fr_stop_order() { local a=($(existing_order)) i; for (( i=${#a[@]}-1; i>=0; i-- )); do printf '%s ' "${a[$i]}"; done; }
fr_spec() { local o=${FR_OTHERS[$1]% }; printf '%s/%s/%s/%s/%s' "$1" "${FR_BROKER[$1]}" "${FR_MANAGER[$1]}" "${FR_GATEWAY[$1]}" "${o// /,}"; }
fr_specs() { local h; for h in $(existing_order); do fr_spec "$h"; printf ' '; done; }

# wait_active <host> <db>... : waits without a time limit (D21: waiting_for master_active, the boot of the databases
# there) until every database is active there: 0. 2 when a node of WA_WATCH (started with the old master) became
# master or to-be-master (B-04: WA_TAKEOVER "<host> <state> <time>"; the caller stops it). 3 when the job's connection
# to <host> or to a node of WA_WATCH is gone (wait_gone; WA_GONE_NODE). 130: cancelled. 4: the job folder full (U15).
# The watched nodes are looked at every 2 s at most; a status that does not come back (time limit, no answer) is
# unknown, never "stopped", and is looked at again, unless the connection to that node is gone.
WA_WATCH=() WA_TAKEOVER="" WA_GONE_NODE=""
# wa_check_watch: 0 nothing seen, 1 a watched node became master or to-be-master (WA_TAKEOVER), 3 the connection to a
# watched node is gone (WA_GONE_NODE; WA_TAKEOVER as well when another one took the master over): every node is looked
# at (a takeover after a gone node is seen too), a gone connection comes first (it cannot be watched any more)
wa_check_watch() {
  local c st took="" gone=""
  for c in "${WA_WATCH[@]}"; do
    on_node "$c" 20 0 hb_status
    if [ "$RC" != 0 ]; then
      [ -z "$gone" ] && wait_gone "$c" && gone=$c
      continue
    fi
    st=$(printf '%s\n' "$OUT" | sed -n 's/.*HA-Node Info (current [^,]*, state \([a-z_-]*\)).*/\1/p' | head -1)
    case $st in master|to-be-master) [ -n "$took" ] || took="$c $st $(date '+%Y-%m-%d %H:%M:%S')" ;; esac
  done
  [ -n "$took" ] && WA_TAKEOVER=$took
  [ -n "$gone" ] && { WA_GONE_NODE=$gone; return 3; }
  [ -n "$took" ] && return 1
  return 0
}
wait_active() {
  local h=$1 db waiting=() m hrc pid f
  shift
  WA_TAKEOVER="" WA_GONE_NODE=""
  wait_set master_active "$h"
  # no temporary file (the job folder full or read-only, U15): an empty name would make "$f".* every hidden file here
  f=$(mktemp "$JOB_DIR/wa.XXXXXX") || { wait_clear; return 4; }
  while :; do
    if [ ${#WA_WATCH[@]} -gt 0 ]; then
      # the old master's state may hang: it is read in the background while the watched nodes are looked at
      ( on_node "$h" 120 0 mode "$@"; printf '%s' "$OUT" > "$f.m"; printf '%s' "$RC" > "$f.rc" ) &
      pid=$!
      while proc_alive "$pid"; do
        # a cancel first (M01), also while the old master's state is read
        cancel_now && { kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; OUT="cancelled"; rm -f "$f" "$f".*; wait_clear; return 130; }
        wa_check_watch || { m=$?; kill "$pid" 2>/dev/null; wait "$pid" 2>/dev/null; rm -f "$f" "$f".*; wait_clear; [ $m = 3 ] && return 3; return 2; }
        proc_alive "$pid" && sleep 1
      done
      wait "$pid" 2>/dev/null
      m=$(cat "$f.m" 2>/dev/null); hrc=$(cat "$f.rc" 2>/dev/null); rm -f "$f".*
    else
      on_node "$h" 120 0 mode "$@"; m=$OUT hrc=$RC
    fi
    waiting=()
    for db in "$@"; do mode_is "$m" "$db" active || waiting+=("$db"); done
    [ ${#waiting[@]} -eq 0 ] && { rm -f "$f"; wait_clear; return 0; }
    # a cancel first (M01)
    cancel_now && { OUT="cancelled"; rm -f "$f"; wait_clear; return 130; }
    # the job folder full (U15): 4, the wait stops
    jd_full && { rm -f "$f"; wait_clear; return 4; }
    # no answer this time: unknown, asked again, unless the connection is gone (M-03)
    if [ "${hrc:-1}" != 0 ] && wait_gone "$h"; then
      WA_GONE_NODE=$h; OUT="the connection to $h broke while waiting for it to become active (the job cannot log in again)"; rm -f "$f"; wait_clear; return 3
    fi
    wait_boot "$h" "${waiting[@]}"
    if [ ${#WA_WATCH[@]} -gt 0 ]; then
      cancel_now && { OUT="cancelled"; rm -f "$f"; wait_clear; return 130; }
      wa_check_watch || { m=$?; rm -f "$f"; wait_clear; [ $m = 3 ] && return 3; return 2; }; sleep 1
    else sleep 3
    fi
  done
}

# fr_wait_master <old master> <db,db> [<node started with it>...]: the one wait of every full start (the full
# restart of node adding, and its undo group_start), without a time limit (D21). The old
# master starts first; nodes started with it (the new nodes: the old master waits in to-be-active for the log copies
# of nodes it has none of) are watched while it is not active. 0: active. 2: a node started with it became master or
# to-be-master (B-04); 3: the job's connection to the old master or to a watched node is gone (M-03; FR_GONE_NODE,
# also when a takeover was seen at the same time: the gone connection comes first): every node started with it (and
# a node that took the master over) is stopped (heartbeat and cub_master), so none of them takes the master over
# unwatched later (a restored node may lag); the old master is left as it is for the diagnosis (rc 3 in a run: its
# heartbeat start not read yet is ended when the job stops, bg_pending_kill). OUT says what
# happened; FR_STALL (job file: stalled_*) records it. 130: cancelled. 4: the job folder full (U15), handled as a
# cancel.
# FR_ALSO_WATCH: the other nodes of the group, stopped now (U12): watched as well while the old master is not active;
# one that became master or to-be-master on its own (a reboot: cubrid service start) is stopped with the others
FR_ALSO_WATCH=() FR_MASTER_BGTAG=""   # FR_MASTER_BGTAG: the tag of the old master's background heartbeat start
# rc 3: FR_GONE_NODE, the node whose connection is gone; FR_GONE_TAG, the tag of its background heartbeat start (none:
# a stopped node of the group, only watched; fr_gone_flags gives the caller the flags of that lost connection)
FR_GONE_NODE="" FR_GONE_TAG=""
fr_gone_flags() {
  if [ -n "$FR_GONE_TAG" ]; then gone_flags "$FR_GONE_NODE" ha_start_bg; LAST_ARGS=$FR_GONE_TAG
  else gone_flags "$FR_GONE_NODE" watch
  fi
}
declare -A FR_BGTAG=()   # host -> the tag of its background heartbeat start in this full start (a cancel ends them)
fr_wait_master() {
  local mh=$1 dbs=() rc c stopped="" note
  IFS=, read -ra dbs <<< "$2"
  shift 2
  WA_WATCH=("$@" "${FR_ALSO_WATCH[@]}") WA_WATCH_ALL=("$@")
  FR_ALSO_WATCH=() FR_GONE_NODE="" FR_GONE_TAG=""
  wait_active "$mh" "${dbs[@]}"; rc=$?
  # active: the nodes started with it are looked at once more (it can be demoted right after; until the other
  # existing nodes start, the nodes started with it are the only other candidates). This narrows the gap, it does
  # not close it: a demotion after this look is an ordinary failover
  local when="while $mh (the old master) was not active"
  if [ $rc = 0 ] && [ ${#WA_WATCH[@]} -gt 0 ]; then
    wa_check_watch; case $? in 1) rc=2 ;; 3) rc=3 ;; esac
    [ $rc = 0 ] || when="right after $mh (the old master) was seen active"
  fi
  # a takeover seen while the connection to the old master or to a watched node is gone: the gone connection comes
  # first (connection_lost; that node can be neither watched nor stopped, and the rollback must log in there again)
  if [ $rc = 2 ]; then
    for c in "$mh" "${WA_WATCH[@]}"; do wait_gone "$c" && { rc=3; WA_GONE_NODE=$c; break; }; done
  fi
  WA_WATCH=()
  [ $rc = 0 ] && { FR_MASTER_BGTAG=""; return 0; }
  if [ $rc = 130 ] || [ $rc = 4 ]; then
    # cancelled while waiting (M01, D21), or the job folder full (4, U15: the wait stops): the background heartbeat
    # starts end (the old master's and those of the nodes started with it; what they left booting is in
    # left_starting), the nodes started with it are stopped as well, so none of them runs unwatched
    for c in "$mh" "$@"; do [ -n "${FR_BGTAG[$c]:-}" ] && start_kill "$c" "hb.${FR_BGTAG[$c]}" "${dbs[@]}"; done
    FR_BGTAG=() FR_MASTER_BGTAG=""
    local unstopped=""
    for c in "$@"; do
      if on_node "$c" 600 0 ha_stop; then stopped+="${stopped:+ }$c"
      else
        log "stopped wait: $c: the stop of its HA failed ($(one_line "$OUT" | cut -c1-200))"; unstopped+="${unstopped:+ }$c"
        # no answer: the stop may still run there; a rollback checks that node first (lost_nodes)
        if [ "$TIMED_OUT" = 1 ] || [ "$NO_RESULT" = 1 ]; then
          lost_add "$c" "$c ha_stop"
        fi
      fi
    done
    JOB[stalled_stopped_nodes]=$stopped JOB[stalled_unstopped]=$unstopped; job_write
    OUT="while $mh (the old master) was not active; the nodes started with it were stopped (${stopped:-none})${unstopped:+, not $unstopped (their HA may still run)}"
    if [ $rc = 4 ]; then OUT="the wait stopped $OUT"; else OUT="cancelled $OUT"; fi
    return $rc
  fi
  if [ $rc = 2 ]; then
    set -- $WA_TAKEOVER; note="$1 became $2 at $3 $4 $when"; c=$1; set -- "${WA_WATCH_ALL[@]}"
    [[ " $* " == *" $c "* ]] || set -- "$@" "$c"
  else
    # rc 3: the node whose connection is gone, and a node that took the master over at the same time (stopped too)
    FR_GONE_NODE=${WA_GONE_NODE:-$mh} FR_GONE_TAG=${FR_BGTAG[${WA_GONE_NODE:-$mh}]:-}
    [ "$FR_GONE_NODE" = "$mh" ] && [ -z "$FR_GONE_TAG" ] && FR_GONE_TAG=$FR_MASTER_BGTAG
    if [ "$FR_GONE_NODE" = "$mh" ]; then note="the connection to $mh (the old master) broke while waiting for it to become active (the job cannot log in again)"
    else note="the connection to $FR_GONE_NODE broke $when (it was watched so that it would not take the master over unseen; the job cannot log in again)"
    fi
    set -- "${WA_WATCH_ALL[@]}"
    if [ -n "$WA_TAKEOVER" ]; then
      read -r c _ <<< "$WA_TAKEOVER"; note+="; $(set -- $WA_TAKEOVER; printf '%s became %s at %s %s' "$1" "$2" "$3" "$4") as well"
      [[ " $* " == *" $c "* ]] || set -- "$@" "$c"
    fi
  fi
  local unstopped=""
  for c in "$@"; do
    # the node whose connection is gone cannot be stopped (lost_nodes: the rollback checks it first)
    if [ $rc = 3 ] && [ "$c" = "$FR_GONE_NODE" ]; then unstopped+="${unstopped:+ }$c"; continue; fi
    if on_node "$c" 600 0 ha_stop; then stopped+="${stopped:+ }$c"
    else
      note+="; $c: the stop of its HA failed ($(one_line "$OUT" | cut -c1-200))"; unstopped+="${unstopped:+ }$c"
      # no answer: the stop may still run there; a rollback checks that node first (as after a cancel)
      { [ "$TIMED_OUT" = 1 ] || [ "$NO_RESULT" = 1 ]; } && { lost_add "$c" "$c ha_stop"; job_write; }
    fi
  done
  # M06: why the old master did not get there, from its own heartbeat start (its output and exit status); not on a
  # connection that is gone (rc 3)
  if [ $rc = 2 ] && [ -n "${FR_MASTER_BGTAG:-}" ]; then
    if [ "${FR_MASTER_HB_END_TAG:-}" = "$FR_MASTER_BGTAG" ]; then OUT=$FR_MASTER_HB_END   # read by full_master_server
    else on_node "$mh" 30 0 ha_start_result "$FR_MASTER_BGTAG"
    fi
    case $OUT in
      RUNNING*) note+="; cubrid heartbeat start on $mh still runs" ;;
      *"RC "*) note+="; cubrid heartbeat start on $mh ended with $(printf '%s\n' "$OUT" | sed -n 's/^RC //p' | tail -1): $(printf '%s\n' "$OUT" | grep -v '^RC ' | grep -v '^[[:space:]]*$' | tail -2 | tr '\n' ' ' | cut -c1-300)" ;;
      *) note+="; the end of cubrid heartbeat start on $mh could not be read ($(call_why))" ;;
    esac
  fi
  FR_MASTER_BGTAG=""
  # the nodes that may still run HA (their stop failed): a field of their own (row 254); only for the stall
  # (master_start_stalled), a gone connection (connection_lost) says them in its message
  [ $rc = 2 ] && { JOB[stalled_takeover]=$WA_TAKEOVER JOB[stalled_stopped_nodes]=$stopped JOB[stalled_unstopped]=$unstopped; job_write; }
  [ -n "$WA_TAKEOVER" ] && log "full start: $note: its HA was stopped"
  # rc 3 in a run (full_wait_master): the old master's heartbeat start that was not read yet (BG_PENDING) is ended
  # when the job stops (bg_pending_kill says how): it is not "left as it is". The stall (2) and a rollback's
  # group_start (no BG_PENDING) leave it
  local left=", and $mh is left as it is"
  [ $rc = 3 ] && [ -n "${BG_PENDING[$mh]:-}" ] && left=""
  OUT="$note. The nodes started with it were stopped (${stopped:-none})${unstopped:+, not $unstopped (their HA may still run)}, the others were not started$left"
  return $rc
}

# bg_result <host> <tag>: the end of a background heartbeat start (ha_start_bg), waited for without a time limit
# (D21: waiting_for ha_start, the boot of the job's databases there). A cancel ends it there (start_kill: RC 130,
# CANCEL_KILLED=1); the connection gone ends the wait (wait_gone: RC 255, the flags of a lost connection)
bg_result() {
  local h=$1 tag=$2 out
  wait_set ha_start "$h"
  while :; do
    if cancel_now; then
      start_kill "$h" "hb.$tag" "${D[@]}"
      wait_clear; OUT="cancelled while cubrid heartbeat start ran on $h"; RC=130; CANCEL_KILLED=1; LAST_ACTION="$h ha_start_bg" LAST_ARGS=$tag
      return 130
    fi
    # the job folder full (U15): the wait stops (state_write_failed); the start is ended when the job stops
    # (bg_pending_kill), or stays in lost_nodes when it cannot be ended. In a rollback (group_start, no
    # bg_pending_kill) it may still run there: lost_nodes, and the rollback is blocked
    if jd_full; then
      local mhr=0; [ "$IN_ROLLBACK" = 1 ] && mhr=1
      wait_clear; NO_RESULT=$mhr MAY_HAVE_RUN=$mhr TIMED_OUT=0 CONN_LOST=0 UNSENT_NO_ANSWER=0 LAST_NOT_SENT=0 LAST_ACTION="$h ha_start_bg" LAST_ARGS=$tag
      OUT="the wait for cubrid heartbeat start on $h stopped"; RC=1; return 1
    fi
    # its end read already by full_master_server (the node removes it once read): that one
    if [ "${FR_MASTER_HB_END_TAG:-}" = "$tag" ]; then out=$FR_MASTER_HB_END
    else on_node "$h" 60 0 ha_start_result "$tag"; out=$OUT
    fi
    if [ "$out" = RUNNING ]; then wait_boot "$h" "${D[@]}"; sleep 2; continue; fi
    if printf '%s\n' "$out" | grep -q '^RC [0-9]*$'; then
      wait_clear; [ "${BG_PENDING[$h]:-}" = "$tag" ] && unset "BG_PENDING[$h]"
      RC=$(printf '%s\n' "$out" | sed -n 's/^RC \([0-9]*\)$/\1/p' | tail -1); OUT=$out
      LAST_ACTION="$h ha_start_bg" LAST_ARGS=$tag
      return "${RC:-1}"
    fi
    if [ "$out" = NOT_STARTED ]; then
      [ "${BG_PENDING[$h]:-}" = "$tag" ] && unset "BG_PENDING[$h]"
      wait_clear; OUT="the end of cubrid heartbeat start on $h cannot be read: its files there are gone"; RC=1; return 1
    fi
    if wait_gone "$h"; then
      wait_clear; gone_flags "$h" ha_start_bg; LAST_ARGS=$tag; OUT="the connection to $h broke while cubrid heartbeat start ran there (the job cannot log in again)"; RC=255
      return 255
    fi
    sleep 2
  done
}

st_full_stop() {   # <no> <host>
  local no=$1 h=$2
  if [ -z "${JOB[full_down_at]:-}" ]; then
    JOB[full_down_at]=$(epoch); job_write
    log "full restart: service interruption starts (stop order: $(fr_stop_order | sed "s/ $//"))"
  fi
  fr_refresh "$h"
  on_node "$h" 900 0 down ${FR_OTHERS[$h]} || { fail command_failed "$h: the stop (heartbeat, databases, broker, gateway, cub_master) left something running: $(one_line "$OUT" | tail -c 300)"; return 1; }
}

# fr_recheck_down <old master> <spec>...: right before the old master starts, every other node of the group has to be
# still stopped (U12: a node rebooted in the stopped window starts HA by itself with heartbeat in service=). One that
# runs HA is stopped again (as its full stop did: <spec> host/broker/manager/gateway/other dbs) and recorded in
# self_started. A status that cannot be read is logged; the wait looks at that node again (FR_ALSO_WATCH)
fr_recheck_down() {
  local mh=$1 s h o st
  shift
  for s in "$@"; do
    IFS=/ read -r h _ _ _ o <<< "$s"
    [ "$h" = "$mh" ] && continue
    is_abandoned "$h" && continue
    on_node "$h" 60 0 hb_status
    [[ $OUT == *"HB_NO_MASTER"* ]] && continue
    if [[ $OUT != *"HA-Node Info"* ]]; then log "$h: its HA state could not be read before $mh starts (watched while waiting): $(call_why)"; continue; fi
    st=$(printf '%s\n' "$OUT" | sed -n 's/.*HA-Node Info (current [^,]*, state \([a-z_-]*\)).*/\1/p' | head -1)
    log "$h runs HA (${st:-unknown}) although the full restart stopped it: stopped again before $mh starts"
    on_node "$h" 900 0 down ${o//,/ } || { fail command_failed "$h started HA by itself while the group was stopped (${st:-unknown}) and could not be stopped again: $(one_line "$OUT" | tail -c 300)"; return 1; }
    JOB[self_started]+="${JOB[self_started]:+ }$h:${st:-unknown}"; job_write
  done
  return 0
}

# bg_not_started <host>: its background heartbeat start was refused with an answer, or not sent (no connection, the
# undo log not written): not started, out of BG_PENDING (a stop does not end or report it). Without an answer to a
# call that was sent it may have started: kept (1)
bg_not_started() {
  { [ "$TIMED_OUT" = 1 ] || { [ "$NO_RESULT" = 1 ] && [ "$MAY_HAVE_RUN" = 1 ]; }; } && return 1
  unset "BG_PENDING[$1]"
}
# ms_not_started <old master>: as bg_not_started; not started: the group is down there as well (master_start_at cleared)
ms_not_started() {
  bg_not_started "$1" || return 0
  JOB[master_start_at]=""; job_write
}
st_full_start_master() {   # <no>
  local h specs=()
  for h in $(existing_order) "${NEW_HOST[@]}"; do
    [ "$h" = "$MASTER_HOST" ] && continue
    if fr_existing "$h"; then specs+=("$(fr_spec "$h")"); else specs+=("$h////"); fi
  done
  fr_recheck_down "$MASTER_HOST" "${specs[@]}" || return 1
  # from here the old master may run HA (with the job's settings) while the group is still down (group_down_note)
  JOB[master_start_at]=$(epoch); job_write
  BG_PENDING[$MASTER_HOST]="$TAG.$1"
  on_node "$MASTER_HOST" 60 0 ha_start_bg "$TAG.$1" || { ms_not_started "$MASTER_HOST"; fail command_failed "$MASTER_HOST: cubrid heartbeat start could not be started: $(one_line "$OUT")"; return 1; }
}

# full_master_server <no>: the old master's servers run again (to-be-active is enough: they take connections), so
# the new nodes' first log copy finds a server that has read the new names
st_full_master_server() {   # <no>: no time limit (D21: waiting_for master_server, the boot of the databases there)
  local db missing i tag=""
  # the old master's background heartbeat start (full_start_master): its end is read while its servers are missing, and
  # a cancel ends it there
  for i in "${!S_ID[@]}"; do [ "${S_ID[$i]}" = full_start_master ] && tag="$TAG.$((i + 1))"; done
  wait_set master_server "$MASTER_HOST"
  while :; do
    missing=""
    if on_node "$MASTER_HOST" 60 0 server_pids "${D[@]}"; then
      for db in "${D[@]}"; do
        printf '%s\n' "$OUT" | awk -v d="$db" '$1 == d && $2 ~ /^[0-9]+$/ { f = 1 } END { exit !f }' || missing+=" $db"
      done
      [ -z "$missing" ] && { wait_clear; log "full restart: the servers of ${D[*]} run on $MASTER_HOST"; return 0; }
    elif wait_gone "$MASTER_HOST"; then
      wait_clear; gone_flags "$MASTER_HOST" ha_start_bg
      fail connection_lost "$MASTER_HOST: the connection broke while waiting for its servers to start (the job cannot log in again)"; return 1
    fi
    if cancel_now; then
      local how=""
      if [ -n "$tag" ]; then
        start_kill "$MASTER_HOST" "hb.$tag" "${D[@]}"
        how=" (its cubrid heartbeat start was ended)"; [ "$KILL_FAILED" = 1 ] && how=" (its cubrid heartbeat start could not be ended: it may still run there)"
      fi
      wait_clear; fail cancelled "cancelled while waiting for the servers of ${D[*]} on $MASTER_HOST$how"; return 1
    fi
    # the job folder full (U15): the wait stops (state_write_failed); its heartbeat start is ended when the job stops
    if jd_full; then
      wait_clear; NO_RESULT=0 MAY_HAVE_RUN=0 TIMED_OUT=0 CONN_LOST=0 LAST_ACTION="$MASTER_HOST ha_start_bg" LAST_ARGS=$tag
      fail command_failed "the wait for the servers of ${D[*]} on $MASTER_HOST stopped"; return 1
    fi
    # the heartbeat start ended with an error and the servers do not run: it failed (no wait for a start that is over)
    # (ha_start_result answers with a failure when the start failed, and its end is read once: its files go then)
    if [ -n "$tag" ] && [ -n "$missing" ]; then
      on_node "$MASTER_HOST" 60 0 ha_start_result "$tag"
      if printf '%s\n' "$OUT" | grep -q '^RC [0-9]*$'; then
        [ "${BG_PENDING[$MASTER_HOST]:-}" = "$tag" ] && unset "BG_PENDING[$MASTER_HOST]"
        local hrc
        hrc=$(printf '%s\n' "$OUT" | sed -n 's/^RC \([0-9]*\)$/\1/p' | tail -1)
        # the servers may have started between the look above and this end: looked at once more
        local end=$OUT
        if [ "$hrc" != 0 ] && on_node "$MASTER_HOST" 60 0 server_pids "${D[@]}"; then
          missing=""
          for db in "${D[@]}"; do
            printf '%s\n' "$OUT" | awk -v d="$db" '$1 == d && $2 ~ /^[0-9]+$/ { f = 1 } END { exit !f }' || missing+=" $db"
          done
          [ -z "$missing" ] && { FR_MASTER_HB_END=$end FR_MASTER_HB_END_TAG=$tag; wait_clear; log "full restart: the servers of ${D[*]} run on $MASTER_HOST (its cubrid heartbeat start ended with $hrc)"; return 0; }
        fi
        OUT=$end
        if [ "$hrc" != 0 ]; then
          wait_clear
          fail command_failed "$MASTER_HOST: cubrid heartbeat start ended with $hrc and the servers of${missing} do not run: $(printf '%s\n' "$OUT" | grep -v '^RC ' | grep -v '^[[:space:]]*$' | tail -2 | tr '\n' ' ' | cut -c1-300)"
          return 1
        fi
        # it ended well: kept for the stall note of full_wait_master (M06), the files are gone
        FR_MASTER_HB_END=$OUT FR_MASTER_HB_END_TAG=$tag; tag=""
      elif [ "$OUT" = NOT_STARTED ]; then [ "${BG_PENDING[$MASTER_HOST]:-}" = "$tag" ] && unset "BG_PENDING[$MASTER_HOST]"; tag=""
      fi
    fi
    wait_boot "$MASTER_HOST" ${missing:-"${D[@]}"}
    sleep 3
  done
}

st_full_wait_master() {
  local rc i with=()
  # the nodes started with the old master (full_start_new steps)
  for i in "${!S_ID[@]}"; do [ "${S_ID[$i]}" = full_start_new ] && with+=("${S_NODE[$i]}"); done
  for i in "${!S_ID[@]}"; do [ "${S_ID[$i]}" = full_start_master ] && FR_MASTER_BGTAG="$TAG.$((i + 1))"; done
  FR_BGTAG=([$MASTER_HOST]=$FR_MASTER_BGTAG)
  for i in "${!S_ID[@]}"; do [ "${S_ID[$i]}" = full_start_new ] && FR_BGTAG[${S_NODE[$i]}]="$TAG.$((i + 1))"; done
  # the existing nodes, still stopped, are watched too (U12)
  FR_ALSO_WATCH=(); for i in $(existing_order); do [ "$i" = "$MASTER_HOST" ] || FR_ALSO_WATCH+=("$i"); done
  fr_wait_master "$MASTER_HOST" "$(join_by , "${D[@]}")" "${with[@]}"; rc=$?
  [ $rc = 130 ] && { fail cancelled "$OUT"; return 1; }
  # the job folder full (U15): state_write_failed (the starts were ended there, start_kill)
  [ $rc = 4 ] && { NO_RESULT=0 MAY_HAVE_RUN=0 TIMED_OUT=0 CONN_LOST=0 LAST_ACTION="$MASTER_HOST ha_start_bg" LAST_ARGS=$FR_MASTER_BGTAG; fail command_failed "$OUT"; return 1; }
  # M-03: the connection to the old master or to a watched node is gone: connection_lost (a heartbeat start may still
  # run there; a stopped node of the group cannot be looked at): the rollback is blocked until the passwords come again
  [ $rc = 3 ] && { fr_gone_flags; fail connection_lost "$OUT"; return 1; }
  if [ $rc != 0 ]; then
    fail master_start_stalled "$OUT"
    return 1
  fi
  JOB[full_downtime_sec]=$(( $(epoch) - ${JOB[full_down_at]:-$(epoch)} )); job_write
  log "full restart: $MASTER_HOST active after ${JOB[full_downtime_sec]} s"
}

st_full_start_existing() {   # <no> <host>: the old master is active
  start_cmd "$2" "$(join_by , "${D[@]}")" ha_start || { fail command_failed "$2: cubrid heartbeat start failed: $(one_line "$OUT" | tail -c 300)"; return 1; }
}

st_full_rest() {   # <no> <host>: the end of a background start, then what ran besides HA
  local no=$1 h=$2 i others
  for i in "${!S_ID[@]}"; do
    case ${S_ID[$i]} in full_start_master|full_start_new) ;; *) continue ;; esac
    [ "${S_NODE[$i]}" = "$h" ] || continue
    bg_result "$h" "$TAG.$((i + 1))" && continue
    # the old master became active (full_wait_master): a start that ended with an error, or whose end cannot be read any
    # more, is taken as started when every database of the job is still
    # active there now: a heartbeat start that fails after its servers came up stops the HA processes again
    # (us_hb_deactivate), so the active seen before its end is not enough. An end that full_master_server read was
    # over before that active. Not a cancel (130) or a lost connection (255)
    if [ "$h" = "$MASTER_HOST" ] && [ "$RC" != 130 ] && [ "$RC" != 255 ] && ! jd_full; then
      local hbend db notact=""
      hbend=$(one_line "$OUT" | tail -c 300)
      if [ "${FR_MASTER_HB_END_TAG:-}" != "$TAG.$((i + 1))" ]; then
        if on_node "$h" 120 0 mode "${D[@]}"; then
          for db in "${D[@]}"; do mode_is "$OUT" "$db" active || notact+=" $db"; done
        else notact=" (its state could not be read: $(call_why))"
        fi
      fi
      if [ -z "$notact" ]; then
        log "$h: its cubrid heartbeat start ended with an error, but it is active: taken as started ($hbend)"
        JOB[run_warnings]+="${JOB[run_warnings]:+; }$h: its cubrid heartbeat start ended with an error ($hbend), but its databases are active: taken as started"
        job_write; continue
      fi
      fail command_failed "$h: cubrid heartbeat start failed ($hbend), and $h is not active any more:$notact"; return 1
    fi
    { fail command_failed "$h: cubrid heartbeat start failed: $(one_line "$OUT" | tail -c 300)"; return 1; }
  done
  if fr_existing "$h"; then
    start_cmd "$h" "$(join_by , ${FR_OTHERS[$h]})" up_rest "${FR_BROKER[$h]}" "${FR_MANAGER[$h]}" "${FR_GATEWAY[$h]}" ${FR_OTHERS[$h]} \
      || { fail command_failed "$h: starting what ran before (broker, gateway, other databases; the manager when gone) failed: $(one_line "$OUT" | tail -c 300)"; return 1; }
  else
    others=${N_OTHERS_UP[$h]}
    [ -n "${others// /}" ] || return 0
    undo_add "$no" "$h" server_stop $others
    start_cmd "$h" "$(join_by , $others)" up_rest 0 0 0 $others || { fail command_failed "$h: cubrid server start $others (without HA) failed: $(one_line "$OUT")"; return 1; }
  fi
}

# hb_no_answer: the last hb_status gave no answer: the call did not come back (time limit, connection, ssh) or the
# node's heartbeat status timed out. Any other answer (with or without HA-Node Info) is an answer
hb_no_answer() { [ "$NO_RESULT" = 1 ] || [ "$TIMED_OUT" = 1 ] || [[ $OUT == *HB_STATUS_TIMEOUT* ]] || { [ "$RC" != 0 ] && [[ $OUT != *"HA-Node Info"* && $OUT != *HB_NO_MASTER* && $OUT != *"not configured for HA"* ]]; }; }

# ha_live <host>: HA really runs there. Its node state is known (a cub_master left after heartbeat stop still prints
# "HA-Node Info (current <host>, state unknown)" without processes), every database of the job has its server
# registered under heartbeat, with a copylogdb from each other node of the node list (replicas are no source).
# HA_LIVE_NOTE says what is missing.
ha_live() {
  local h=$1 st db x missing=""
  HA_LIVE_NOTE="" HA_LIVE_UNKNOWN=0
  on_node "$h" 60 0 hb_status
  # no answer (time limit, lost connection, ssh failure, the status itself timed out): unknown, not "stopped"
  if hb_no_answer; then HA_LIVE_UNKNOWN=1; HA_LIVE_NOTE="status unknown: no answer from heartbeat status"; return 1; fi
  # no cub_master there (a node the job or the rollback stopped): HA surely does not run
  if [[ $OUT == *HB_NO_MASTER* ]]; then HA_LIVE_NOTE="cub_master does not run"; return 1; fi
  st=$(printf '%s\n' "$OUT" | sed -n 's/.*HA-Node Info (current [^,]*, state \([a-z_-]*\)).*/\1/p' | head -1)
  if [ -z "$st" ] || [ "$st" = unknown ]; then HA_LIVE_NOTE="node state ${st:-none}"; return 1; fi
  for db in "${D[@]}"; do
    printf '%s\n' "$OUT" | grep -qE "^[[:space:]]*Server $db \(pid [0-9]+, state registered" || missing+=" server $db"
    for x in $(printf '%s\n' "$OUT" | sed -n 's/^[[:space:]]*Node \([^ ]*\) (priority [0-9]*, state \([a-z_-]*\)).*/\1 \2/p' | awk -v me="$h" '$1 != me && $2 != "replica" { print $1 }'); do
      [[ $OUT == *"Copylogdb $db@$x:"* ]] || missing+=" copylogdb $db@$x"
      # and its applier (registered under heartbeat: a stopped or failed one leaves no line)
      printf '%s\n' "$OUT" | grep -qE "^[[:space:]]*Applylogdb $db@localhost:.*/${db}_$x \(pid [0-9]+, state registered" || missing+=" applylogdb $db from $x"
    done
  done
  [ -z "$missing" ] || { HA_LIVE_NOTE="state $st, missing:$missing"; return 1; }
  return 0
}

# ha_state <host>: 0 HA runs, 1 it does not, 2 unknown after three tries (OUT says so)
ha_state() {
  local i
  for i in 1 2 3; do
    ha_live "$1" && return 0
    [ "$HA_LIVE_UNKNOWN" = 1 ] || return 1
    sleep 2
  done
  OUT="$1: $HA_LIVE_NOTE (three tries)"
  return 2
}

# ha_before_note <host>: how HA ran on an existing node when the job checked it (ha_before in the job folder:
# "host<TAB>ok|partial|unknown<TAB>note"). The rollback asks only the nodes where it fully ran to run it again
ha_before_note() {
  local st=ok
  ha_live "$1" || { st=partial; [ "$HA_LIVE_UNKNOWN" = 1 ] && st=unknown; }
  printf '%s\t%s\t%s\n' "$1" "$st" "$(one_line "$HA_LIVE_NOTE")" >> "$JOB_DIR/ha_before"
  [ "$st" = ok ] || log "$1: HA does not fully run before the job ($HA_LIVE_NOTE)"
}
ha_before_of() { awk -F'\t' -v h="$1" '$1 == h { s = $2; n = $3 } END { if (s != "") print s "\t" n }' "$JOB_DIR/ha_before" 2>/dev/null; }
# rb_touched <host>: the job stopped or restarted HA processes of that node (an undo line that starts them again:
# ha_stop, master_start there, or the group start after a full restart stopped the group). repl stop of a
# new node's copy, reload and file undos stop no HA process of the node
rb_touched() {
  [ -n "${JOB[full_down_at]:-}" ] && return 0
  awk -F'\t' -v h="$1" '$1 == "U" && $4 == h && ($5 == "ha_stop" || $5 == "master_start") { f = 1 } END { exit !f }' "$UNDO"
}

# rb_check_ha: after a rollback, the nodes that ran HA before run it again (up to 60 s each to register); RB_NOTE.
# A node where HA did not fully run when the job checked it is not asked (RB_HA_WARN says so), unless the job stopped
# or restarted HA there: then it is asked, and HA not running there is a warning (RB_HA_WARN_TOUCHED). A node where it ran,
# that the job never stopped or restarted, and where it does not run now: RB_HA_WARN, not a failure (every undo is
# done, nothing of the job is left there, and a new job refuses a node that is not active or standby anyway). A node the job stopped or restarted: rollback_incomplete as before
RB_HA_WARN=""
rb_check_ha() {
  local h i bad="" bf live partial
  RB_HA_WARN="" RB_HA_WARN_NODES="" RB_HA_WARN_TOUCHED=""
  [ ${#D[@]} -gt 0 ] || read -ra D <<< "${JOB[db_names]:-}"
  for h in "${EX_HOST[@]}" $( [ "${JOB[case]:-0}" = 1 ] || [ "${JOB[case]:-0}" = 2 ] || echo "$L"); do
    is_abandoned "$h" && continue
    bf=$(ha_before_of "$h") partial=0
    if [ -n "$bf" ] && [ "${bf%%$'\t'*}" != ok ]; then
      if ! rb_touched "$h"; then
        RB_HA_WARN+="${RB_HA_WARN:+; }$h: not checked, HA did not fully run there when the job started (${bf#*$'\t'})"
        continue
      fi
      partial=1
    fi
    # M19: no record of the node's HA when the job started, and the job did not stop or restart it: a warning only
    if [ -z "$bf" ] && ! rb_touched "$h"; then
      ha_live "$h" || { RB_HA_WARN+="${RB_HA_WARN:+; }$h: HA does not run now ($HA_LIVE_NOTE); its HA state when the job started was not recorded, and the job did not stop or restart it there"; RB_HA_WARN_NODES+="${RB_HA_WARN_NODES:+ }$h"; }
      continue
    fi
    live=1
    for i in $(seq 1 13); do ha_live "$h" && { live=0; break; }; [ "$i" = 13 ] || sleep 5; done
    [ $live = 0 ] && continue
    if [ $partial = 1 ]; then
      RB_HA_WARN+="${RB_HA_WARN:+; }$h: HA does not run now ($HA_LIVE_NOTE); it did not fully run there when the job started (${bf#*$'\t'}), and the job stopped or restarted it there"
      RB_HA_WARN_TOUCHED+="${RB_HA_WARN_TOUCHED:+ }$h"
    elif [ -n "$bf" ] && ! rb_touched "$h"; then
      RB_HA_WARN+="${RB_HA_WARN:+; }$h: HA does not run now ($HA_LIVE_NOTE); it ran when the job started and the job did not stop or restart it there"
      RB_HA_WARN_NODES+="${RB_HA_WARN_NODES:+ }$h"
    else
      bad+="${bad:+; }$h: HA does not run after the rollback ($HA_LIVE_NOTE)"
      RB_HA_NODES+="${RB_HA_NODES:+ }$h"
      [ -n "$RB_FAIL_NODE" ] || { RB_FAIL_NODE=$h RB_FAIL_CMD="cubrid heartbeat status" RB_FAIL_OUT=$HA_LIVE_NOTE; }
    fi
  done
  [ -z "$bad" ] && return 0
  RB_NOTE="${RB_NOTE:+$RB_NOTE; }$bad"
  return 1
}

# undo: group_start <db,db> <spec>... (spec host/broker/manager/gateway/db,db; the old master first). Runs after
# every file is back (the undo log runs backwards). Every node that still runs HA stops first (replicas, slaves, the
# old master last; the same stop as the full restart, the manager keeps running): a running cub_master keeps the names and the log
# copies it started with, and a reload does not drop them. Then the old master starts first (with the next node
# right after it, as it may wait for one); when it does not become active nothing more is started.
# M02: the node and command a group_start (rollback) failed on; the undo line itself is the old master's
GS_FAIL_NODE="" GS_FAIL_CMD=""
gs_failed() { GS_FAIL_NODE=${1:-${LAST_ACTION%% *}} GS_FAIL_CMD=$(last_cmd); }
group_start() {
  local dbs=() specs=() s h mh bgtag="$TAG.0" i bgs=() b m g o rc
  IFS=, read -ra dbs <<< "$1"
  shift
  specs=()
  for s in "$@"; do is_abandoned "${s%%/*}" || specs+=("$s"); done
  if is_abandoned "${1%%/*}"; then OUT="the old master ${1%%/*} was abandoned: the HA group is not started by the rollback (start it by hand from the node that has the newest data)"; GS_FAIL_NODE=${1%%/*} GS_FAIL_CMD="group_start"; return 1; fi
  # skipped only when the status surely shows no HA there; no answer stops it anyway (down is idempotent)
  ha_surely_off() { on_node "$1" 60 0 hb_status; [ "$RC" = 0 ] && [[ $OUT != *"HA-Node Info"* ]]; }
  mh=${specs[0]%%/*}
  # the job failed before the first node stopped: the running group never read the edited files, nothing to restart
  if [ -z "${JOB[full_down_at]:-}" ]; then log "rollback: the full restart had not stopped any node: the HA group is left as it is"; return 0; fi
  JOB[detail]="the HA group restarts with the settings from before (stop: replicas, slaves, $mh last; start: $mh first): the service stops until $mh is active"
  job_write
  log "rollback: ${JOB[detail]}"
  for (( i=${#specs[@]}-1; i>=0; i-- )); do
    IFS=/ read -r h b m g o <<< "${specs[$i]}"
    ha_surely_off "$h" || on_node "$h" 900 0 down ${o//,/ } || { gs_failed; return 1; }
    # the old master stops last: once its stop is done (or it surely runs no HA) the group is stopped until it is
    # active again (group_down, also when this rollback is cancelled, fails or is blocked before that)
    [ "$i" = 0 ] && ! group_down && { JOB[rb_down_at]=$(epoch); job_write; }
    # the old master is stopped again: its earlier HA start (the run's) no longer counts
    [ "$i" = 0 ] && [ -n "${JOB[master_start_at]:-}" ] && { JOB[master_start_at]=""; job_write; }
  done
  # a cancel (D21) after the stops (the stop of a node is not cut short): the group stays stopped, nothing is started
  cancel_now && { OUT="cancelled before the group started again"; GS_FAIL_NODE=$mh GS_FAIL_CMD="group_start"; return 1; }
  # from here the old master may run HA again while the group is still down (group_down_note says it)
  JOB[master_start_at]=$(epoch); job_write
  on_node "$mh" 60 0 ha_start_bg "$bgtag" || { ms_not_started "$mh"; gs_failed; return 1; }
  bgs+=("$mh")
  for (( i=1; i<${#specs[@]}; i++ )); do
    h=${specs[$i]%%/*}
    sleep 2
    on_node "$h" 60 0 ha_start_bg "$bgtag" || { gs_failed; return 1; }
    bgs+=("$h")
    break
  done
  FR_MASTER_BGTAG=$bgtag
  FR_BGTAG=(); for h in "${bgs[@]}"; do FR_BGTAG[$h]=$bgtag; done
  FR_ALSO_WATCH=(); for s in "${specs[@]:1}"; do h=${s%%/*}; [[ " ${bgs[*]} " == *" $h "* ]] || FR_ALSO_WATCH+=("$h"); done
  fr_wait_master "$mh" "$(join_by , "${dbs[@]}")" "${bgs[@]:1}"; rc=$?
  if [ $rc != 0 ]; then
    GS_FAIL_NODE=$mh GS_FAIL_CMD="wait for active"
    # M-03: the connection to the old master or to a watched node is gone: a heartbeat start may still run there, or
    # that stopped node cannot be looked at (blocked, connection_gone)
    [ $rc = 3 ] && { fr_gone_flags; GS_FAIL_NODE=$FR_GONE_NODE; }
    return 1
  fi
  # the downtime of the run's full restart is kept; it is set here only when the group was down since the run
  [ -n "${JOB[full_downtime_sec]:-}" ] || JOB[full_downtime_sec]=$(( $(epoch) - ${JOB[full_down_at]:-$(epoch)} ))
  JOB[rb_down_at]=""; job_write
  for s in "${specs[@]}"; do
    h=${s%%/*}
    cancel_now && { OUT="cancelled before $h started"; GS_FAIL_NODE=$h GS_FAIL_CMD="group_start"; return 1; }
    if [[ " ${bgs[*]} " == *" $h "* ]]; then bg_result "$h" "$bgtag" || { gs_failed; return 1; }
    else
      ha_state "$h"; case $? in 1) start_cmd "$h" "$(join_by , "${dbs[@]}")" ha_start || { gs_failed; return 1; } ;; 2) gs_failed "$h"; return 1 ;; esac
    fi
    IFS=/ read -r _ b m g o <<< "$s"
    start_cmd "$h" "$o" up_rest "$b" "$m" "$g" ${o//,/ } || { gs_failed; return 1; }
  done
  return 0
}

lc() { printf '%s' "$1" | tr 'A-Z' 'a-z'; }

# ------------------------------------------------ F: verify, cleanup

st_verify() {   # <no> <host>: standby, and a log copy from every other ha_node_list node
  local no=$1 h=$2 db x want=() missing last="" end=$(( $(epoch) + 120 ))
  for x in $(list_hosts "$(final_node_list)"); do [ "$x" = "$h" ] || want+=("$x"); done
  while [ "$(epoch)" -lt "$end" ]; do
    # a call without an answer is no "not yet": the step stops on it with the reason
    missing=()
    if ! on_node "$h" 120 0 mode "${D[@]}"; then missing+=("cannot read the HA mode of ${D[*]}: $(call_why)")
    else
      for db in "${D[@]}"; do mode_is "$OUT" "$db" standby || missing+=("$db not standby"); done
    fi
    if [ ${#missing[@]} -eq 0 ]; then
      if ! on_node "$h" 60 0 hb_status; then missing+=("cannot read the heartbeat status: $(call_why)")
      else
        for db in "${D[@]}"; do
          for x in "${want[@]}"; do [[ $OUT == *"Copylogdb $db@$x:"* ]] || missing+=("no copy of $db from $x"); done
        done
      fi
    fi
    if [ ${#missing[@]} -eq 0 ]; then
      for db in "${D[@]}"; do repl_verify "$h" "$db" || return 1; done
      return 0
    fi
    last=$(join_by , "${missing[@]}")
    [ "$CANCEL" = 1 ] && { fail cancelled cancelled; return 1; }
    sleep 3
  done
  fail verify_failed "$h: $last"
}

# lsa_ge <pageid|offset> <pageid|offset>
lsa_ge() {
  local a=$1 b=$2
  [[ $a =~ ^-?[0-9]+\|-?[0-9]+$ && $b =~ ^-?[0-9]+\|-?[0-9]+$ ]] || return 1
  [ "${a%|*}" -gt "${b%|*}" ] || { [ "${a%|*}" -eq "${b%|*}" ] && [ "${a#*|}" -ge "${b#*|}" ]; }
}

# repl_verify <host> <db>: the node replicates from the master, without writing to the database.
# - Its copylogdb and applylogdb for the master run and keep their pids while it is checked (heartbeat status): a
#   restart starts the check again; a second one fails (a process that dies and is started again applies nothing).
# - Within REPL_SEC its applier reaches the master's log end as it was at the first look (applyinfo: the Final LSA
#   the applier saves). The applier saves it only when it applied rows (log_applier.c la_check_time_commit), so a
#   master that writes nothing leaves it behind. Then the copied log itself is read (applyinfo -p): when no
#   replication record (LOG_REPLICATION_DATA 39, LOG_REPLICATION_STATEMENT 40) lies between the lower of the saved
#   Required and Final LSA and that log end, and the copy has reached it, there is nothing to apply.
# - It passes only after the pids stayed the same for REPL_STABLE_SEC.
# The values go to repl_checks (status replication_checks; basis applied_lsa or no_replication_records).
REPL_LINES=() REPL_STABLE_SEC=10 REPL_SCAN_MAX=20 RB_BLOCK_NODE="" RB_BLOCK_CMD="" RB_BLOCK_REASON="" REPL_INFO=""
RB_FAILS="" RB_FAIL_NODE="" RB_FAIL_CMD="" RB_FAIL_OUT="" RB_HA_NODES=""
# repl_put <host> <db> <verified yes|no> <message> [<basis>], from REPL_INFO (the last repl_info output: the scan of the
# copied log and the pid check run other commands in between)
repl_put() {
  local i=$REPL_INFO
  REPL_LINES+=("$1"$'\t'"$2"$'\t'"$3"$'\t'"$(kv "$i" MASTER_EOF)"$'\t'"$(kv "$i" COPIED_APPEND)"$'\t'"$(kv "$i" APPLIED_FINAL)"$'\t'"$(kv "$i" COPY_DELAY)"$'\t'"$(kv "$i" APPLY_DELAY)"$'\t'"$(one_line "$4")"$'\t'"$TARGET_LSA"$'\t'"${5:-}")
  printf '%s\n' "${REPL_LINES[@]}" > "$JOB_DIR/repl_checks.tmp" && mv -f "$JOB_DIR/repl_checks.tmp" "$JOB_DIR/repl_checks" && status_json_write "$JOB_DIR"
}
lsa_lt() { ! lsa_ge "$1" "$2"; }
# repl_pids <host> <db>: "<copylogdb pid> <applylogdb pid>" of the replication from the master ("none" when missing)
repl_pids() {   # prints "fail" when the status gave no answer (it runs in a subshell: the caller looks at that)
  local c a
  on_node "$1" 60 0 hb_status || { printf 'fail'; return 1; }
  c=$(printf '%s\n' "$OUT" | sed -n "s|^[[:space:]]*Copylogdb $2@$MASTER_HOST:.* (pid \([0-9]*\),.*|\1|p" | head -1)
  a=$(printf '%s\n' "$OUT" | sed -n "s|^[[:space:]]*Applylogdb $2@localhost:.*/$2_$MASTER_HOST (pid \([0-9]*\),.*|\1|p" | head -1)
  printf '%s %s' "${c:-none}" "${a:-none}"
}
# repl_nothing_to_apply <host> <db> <dir> <from lsa> <to lsa>: no replication record in [from, to) of the copied log
repl_nothing_to_apply() {
  local h=$1 db=$2 dir=$3 from=$4 to=$5 fp tp pg off ty
  fp=${from%|*} tp=${to%|*}
  [ $(( tp - fp )) -le "$REPL_SCAN_MAX" ] || { SCAN_NOTE="more than $REPL_SCAN_MAX pages to read"; return 1; }
  on_node "$h" 600 0 repl_scan "$db" "$dir" "$fp" "$tp" || { SCAN_NOTE="the copied log could not be read"; return 1; }
  if [[ $OUT == *SCAN_FAILED* ]]; then SCAN_NOTE="a page of the copied log could not be read ($(printf '%s\n' "$OUT" | grep -m1 SCAN_FAILED))"; return 1; fi
  while read -r _ pg off ty; do
    [ -n "$ty" ] || continue
    lsa_ge "$pg|$off" "$from" && lsa_lt "$pg|$off" "$to" || continue
    if [ "$ty" = 39 ] || [ "$ty" = 40 ]; then SCAN_NOTE="replication record (type $ty) at $pg|$off not applied yet"; return 1; fi
  done < <(printf '%s\n' "$OUT" | grep '^REC ')
  return 0
}
repl_verify() {
  local h=$1 db=$2 dir end me ce cd ad af ar why pids pids0 restarts=0 stable_since from info
  dir="${N_HOME[$h]:-${N_COPYBASE[$h]}}/${db}_$MASTER_HOST"
  TARGET_LSA="" SCAN_NOTE="" REPL_INFO=""
  # M13: the replication processes may appear a moment after HA started: asked again for 30 s before the verdict
  local t30=$(( $(epoch) + 30 ))
  while :; do
    pids0=$(repl_pids "$h" "$db")
    [ "$pids0" != fail ] && [[ $pids0 != *none* ]] && break
    [ "$(epoch)" -lt "$t30" ] || break
    [ "$CANCEL" = 1 ] && { fail cancelled cancelled; return 1; }
    sleep 3
  done
  if [ "$pids0" = fail ]; then
    why="the heartbeat status of $h gave no answer"
    repl_put "$h" "$db" no "$why"; fail repl_not_verified "$h: $why"; return 1
  fi
  if [[ $pids0 == *none* ]]; then
    why=""; [[ ${pids0% *} == none ]] && why="no copylogdb of $db from $MASTER_HOST"
    [[ ${pids0#* } == none ]] && why="${why:+$why, }no applylogdb of $db from $MASTER_HOST"
    # the positions as they are (the copied log may be there from before): the report shows them anyway
    on_node "$h" 60 0 repl_info "$db" "$MASTER_HOST" "$dir" && REPL_INFO=$OUT
    repl_put "$h" "$db" no "$why"
    fail repl_not_verified "$h: $why"
    return 1
  fi
  stable_since=$(epoch)
  end=$(( $(epoch) + REPL_SEC ))
  while :; do
    # a read without an answer is asked again within the time; when the time is up it is the reason
    local rnote=""
    if ! on_node "$h" 60 0 repl_info "$db" "$MASTER_HOST" "$dir"; then rnote="the replication positions of $db could not be read: $(call_why)"
    else
      info=$OUT REPL_INFO=$OUT
      pids=$(repl_pids "$h" "$db")
      [ "$pids" = fail ] && rnote="the heartbeat status of $h gave no answer"
    fi
    if [ -n "$rnote" ]; then
      if [ "$(epoch)" -ge "$end" ]; then repl_put "$h" "$db" no "$rnote"; fail repl_not_verified "$h: $rnote"; return 1; fi
      log "$h: $rnote (asked again)"
      [ "$CANCEL" = 1 ] && { fail cancelled cancelled; return 1; }
      sleep 5; continue
    fi
    OUT=$info
    if [ "$pids" != "$pids0" ]; then
      restarts=$(( restarts + 1 ))
      if [ "$restarts" -ge 2 ] || [[ $pids == *none* ]]; then
        why="the replication processes of $db from $MASTER_HOST restarted while they were checked (copylogdb, applylogdb pids: $pids0 then $pids)"
        repl_put "$h" "$db" no "$why"
        fail repl_not_verified "$h: $why"
        return 1
      fi
      log "$h: $db replication processes restarted ($pids0 -> $pids): the check starts again"
      pids0=$pids TARGET_LSA="" stable_since=$(epoch)
    fi
    me=$(kv "$OUT" MASTER_EOF); ce=$(kv "$OUT" COPIED_APPEND); cd=$(kv "$OUT" COPY_DELAY); ad=$(kv "$OUT" APPLY_DELAY)
    af=$(kv "$OUT" APPLIED_FINAL); ar=$(kv "$OUT" APPLIED_REQUIRED)
    [ -z "$TARGET_LSA" ] && [[ $me == *"|"* ]] && TARGET_LSA=$me
    if [ -n "$TARGET_LSA" ] && [ $(( $(epoch) - stable_since )) -ge "$REPL_STABLE_SEC" ]; then
      if lsa_ge "$af" "$TARGET_LSA"; then
        repl_put "$h" "$db" yes "applied up to the master's log end at the start of the check" applied_lsa; return 0
      fi
      if [ "$cd" = 0 ] && lsa_ge "$ce" "$TARGET_LSA" && [[ $af == *"|"* ]]; then
        from=$af; [[ $ar == *"|"* ]] && lsa_lt "$ar" "$af" && from=$ar
        SCAN_NOTE=""
        if repl_nothing_to_apply "$h" "$db" "$dir" "$from" "$TARGET_LSA"; then
          repl_put "$h" "$db" yes "the copy reached the master's log end and the copied log has no replication record between $from and $TARGET_LSA (the applier saves its position only when it applies rows)" no_replication_records
          return 0
        fi
      fi
    fi
    if [ "$(epoch)" -ge "$end" ]; then
      why="did not catch up with $MASTER_HOST in $REPL_SEC s (master log end ${me:-unknown}, copied ${ce:-unknown}, applied ${af:-unknown}, delay: copy ${cd:-?} pages, apply ${ad:-?} pages)"
      [ -n "$SCAN_NOTE" ] && why+="; $SCAN_NOTE"
      [ -n "$(kv "$info" NOTE)" ] && why+="; applyinfo: $(kv "$info" NOTE)"
      repl_put "$h" "$db" no "$why"
      fail repl_not_caught_up "$h $db: $why"
      return 1
    fi
    [ "$CANCEL" = 1 ] && { fail cancelled cancelled; return 1; }
    sleep 5
  done
}

# st_nodes_seen (U16): after HA started, every node of the group lists every other one in its heartbeat status with a
# state other than unknown: they hear each other (UDP ha_port_id). The checks before only went from this server to
# each node. Asked again within NODES_SEEN_SEC (heartbeats come every few seconds)
NODES_SEEN_SEC=90
st_nodes_seen() {
  local hosts=() end=$(( $(epoch) + NODES_SEEN_SEC )) h x miss st
  for h in $(existing_order) "${NEW_HOST[@]}"; do is_abandoned "$h" || hosts+=("$h"); done
  while :; do
    miss=""
    for h in "${hosts[@]}"; do
      on_node "$h" 40 0 hb_status
      if [[ $OUT != *"HA-Node Info"* ]]; then miss+="$h: no heartbeat status ($(call_why)); "; continue; fi
      for x in "${hosts[@]}"; do
        [ "$x" = "$h" ] && continue
        st=$(printf '%s\n' "$OUT" | awk -v n="$x" '$1 == "Node" && $2 == n { s = $0; sub(/.*state /, "", s); sub(/\).*/, "", s); print s; exit }')
        case $st in ""|unknown) miss+="$h does not see $x (${st:-not listed}); " ;; esac
      done
    done
    [ -z "$miss" ] && return 0
    [ "$(epoch)" -lt "$end" ] || { JOB[nodes_not_seen]=${miss%; }; fail nodes_not_seen "after $NODES_SEEN_SEC s: ${miss%; }"; return 1; }
    [ "$CANCEL" = 1 ] && { fail cancelled cancelled; return 1; }
    sleep 3
  done
}

st_verify_existing() {   # every existing node copies the new slaves' logs, and its databases are in their mode
  # M13: asked again for 30 s (a copylogdb starts a moment after the node's HA does); the last reason stays
  local h db x why want end=$(( $(epoch) + 30 ))
  while :; do
    why=""
    for h in "$L" "${EX_HOST[@]}"; do
      if [ ${#NEW_SLAVES[@]} -gt 0 ]; then
        if ! on_node "$h" 60 0 hb_status; then why="$h: cannot read the heartbeat status: $(call_why)"; break; fi
        for db in "${D[@]}"; do
          for x in "${NEW_SLAVES[@]}"; do
            [[ $OUT == *"Copylogdb $db@$x:"* ]] || { why="$h: no copy of $db from $x"; break 3; }
          done
        done
      fi
      want=standby; [ "$h" = "$MASTER_HOST" ] && want=active
      if ! on_node "$h" 120 0 mode "${D[@]}"; then why="$h: cannot read the HA mode: $(call_why)"; break; fi
      for db in "${D[@]}"; do mode_is "$OUT" "$db" "$want" || { why="$h: $db is not $want ($(printf '%s\n' "$OUT" | grep "^$db " | head -1))"; break 2; }; done
    done
    [ -z "$why" ] && return 0
    [ "$(epoch)" -lt "$end" ] || { fail verify_failed "$why"; return 1; }
    [ "$CANCEL" = 1 ] && { fail cancelled cancelled; return 1; }
    sleep 3
  done
}

st_cleanup() {   # the backup files are not needed any more; what could not be removed is reported (backup_left),
                 # the job itself has succeeded
  local h left=""
  rm -rf "${BK_PATH:?}/$TAG" || left+="$L:$BK_PATH/$TAG;"
  [ -e "$BK_PATH/$TAG" ] && [[ $left != *"$L:"* ]] && left+="$L:$BK_PATH/$TAG;"
  rmdir "$BK_PATH" 2>/dev/null
  for h in "${NEW_HOST[@]}"; do
    on_node "$h" 600 0 remove "$(rbk_root "$h")/$TAG" || left+="$h:$(rbk_root "$h")/$TAG;"
    on_node "$h" 60 0 rmdir_empty "$(rbk_root "$h")"
  done
  if [ -n "$left" ]; then
    JOB[backup_left]=$left; job_write
    log "the backup files could not all be removed (remove them by hand): $left"
  fi
  return 0
}

# ------------------------------------------------ step list

# the existing nodes in the order they learn the new nodes (S17, S18): the master first, then the slaves, then the
# replicas; a slave that runs the job comes right after the master (case 5), a replica after the slaves (case 6)
existing_order() {
  local i out=("$MASTER_HOST")
  [ "$L" != "$MASTER_HOST" ] && [ "$LOCAL_STATE" = slave ] && out+=("$L")
  for i in "${!EX_HOST[@]}"; do [ "${EX_ROLE[$i]}" = slave ] && out+=("${EX_HOST[$i]}"); done
  [ "$L" != "$MASTER_HOST" ] && [ "$LOCAL_STATE" = replica ] && out+=("$L")
  for i in "${!EX_HOST[@]}"; do [ "${EX_ROLE[$i]}" = replica ] && out+=("${EX_HOST[$i]}"); done
  printf '%s ' "${out[@]}"
}

# One cycle for every case; the promotion (S4-S8) is there only for a single server. Stage numbers (S1..S21)
# never go backwards: a stage done per database and per node is done for all of them before the next stage.
build_steps() {
  local h db
  S_ID=() S_TITLE=() S_NODE=() S_DB=() S_STATE=() S_DETAIL=() S_STAGE=()
  step_add S1 precheck "Check this server" "" ""
  for h in "${EX_HOST[@]}"; do step_add S2 node_check_existing "Check an existing node" "$h" ""; done
  for h in "${NEW_HOST[@]}"; do step_add S2 node_check_new "Check a new node" "$h" ""; done
  step_add S3 preflight_server "Try the backup folder" "$L" ""
  for h in "${NEW_HOST[@]}"; do step_add S3 preflight_new "Try a transfer and the folders the restore writes" "$h" ""; done
  # what an earlier node of the same name left (found by the checks above): before anything changes, and before the
  # backup so that the master's row does not go to the new node with it
  if [ ${#OLDREC[@]} -gt 0 ]; then
    step_add R3 old_records_check "Earlier node of the same name: check the dba logins and that its replication does not run" "" ""
    for h in $(oldrec_nodes); do step_add R3 old_records_remove "Earlier node of the same name: remove its log copy folder, then its applied position" "$h" ""; done
  fi
  if [ "$LOCAL_STATE" = single ]; then
    step_add S4 convert_stop "Promote to HA master: stop the running databases (service stops)" "$L" ""
    step_add S5 convert_config "Promote to HA master: write the HA settings" "$L" ""
    step_add S6 convert_restart "Promote to HA master: start the HA databases under heartbeat" "$L" ""
    step_add S7 convert_verify "Promote to HA master: check that they are the active master (service resumes)" "$L" ""
    step_add S8 convert_start_others "Promote to HA master: start the other databases again without HA" "$L" ""
  fi
  for db in "${D[@]}"; do step_add S9 backup "Back up the database online" "$L" "$db"; done
  for db in "${D[@]}"; do for h in "${NEW_HOST[@]}"; do step_add S10 send_backup "Send the backup" "$h" "$db"; done; done
  for h in "${NEW_HOST[@]}"; do step_add S11 new_config "Write the new node's HA settings" "$h" ""; done
  for db in "${D[@]}"; do for h in "${NEW_HOST[@]}"; do step_add S12 keep_old_db "Keep the old database aside" "$h" "$db"; done; done
  for db in "${D[@]}"; do for h in "${NEW_HOST[@]}"; do step_add S13 restore "Restore" "$h" "$db"; done; done
  # before the first log copy: the master has to list the new nodes (CBRD-28136), see st_existing_config
  for h in $(existing_order); do step_add S17 existing_config "Add the new nodes to the HA settings (files)" "$h" ""; done
  # with the full restart the first log copy comes from the restarted master (it has read the new names), see S18
  if [ "$FULL_RESTART" = 0 ]; then
    for db in "${D[@]}"; do for h in "${NEW_HOST[@]}"; do step_add S14 first_copylog "First copy of the replication log" "$h" "$db"; done; done
  fi
  if [ "$START_HA" = 1 ] && [ "$FULL_RESTART" = 0 ]; then
    for h in "${NEW_SLAVES[@]}"; do step_add S15 new_ha_start_slave "Start HA on the new slave" "$h" ""; done
    for h in "${NEW_REPLICAS[@]}"; do step_add S15 new_ha_start_replica "Start HA on the new replica" "$h" ""; done
    if [ ${#NEW_SLAVES[@]} -ge 2 ]; then
      for h in "${NEW_SLAVES[@]}"; do step_add S16 peer_repl_start "Start replication between the new slaves" "$h" ""; done
    fi
  fi
  if [ "$FULL_RESTART" = 0 ]; then
    for h in $(existing_order); do step_add S17 existing_reload "Reload HA on the existing node (it learns the new nodes)" "$h" ""; done
  fi
  if [ "$FULL_RESTART" = 1 ]; then
    for h in $(fr_stop_order); do step_add S18 full_stop "Full restart: stop HA, the databases, broker, gateway and cub_master (the manager keeps running)" "$h" ""; done
    step_add S18 full_start_master "Full restart: start HA on the old master" "$MASTER_HOST" ""
    step_add S18 full_master_server "Full restart: wait until the old master's databases run (with the new names)" "$MASTER_HOST" ""
    for db in "${D[@]}"; do for h in "${NEW_HOST[@]}"; do step_add S18 full_first_copylog "First copy of the replication log (from the restarted master)" "$h" "$db"; done; done
    for h in "${NEW_HOST[@]}"; do step_add S18 full_start_new "Full restart: start HA on the new node (without waiting for the master)" "$h" ""; done
    step_add S18 full_wait_master "Full restart: wait until the old master is active" "$MASTER_HOST" ""
    for h in $(existing_order); do
      [ "$h" = "$MASTER_HOST" ] || step_add S18 full_start_existing "Full restart: start HA on the existing node" "$h" ""
    done
    for h in $(existing_order) "${NEW_HOST[@]}"; do
      step_add S18 full_rest "Full restart: start the other databases, broker and gateway that ran before, and the manager if it stopped" "$h" ""
    done
  elif [ ${#NEW_SLAVES[@]} -ge 1 ]; then
    for h in $(existing_order); do step_add S18 existing_repl_start "Start replication of the new slaves" "$h" ""; done
  fi
  if [ "$START_HA" = 1 ]; then
    step_add S19 nodes_seen "Check that the nodes see each other (heartbeat)" "" ""
    for h in "${NEW_HOST[@]}"; do step_add S19 verify "Check that the new node is standby, copies the other nodes' logs and replicates from the master" "$h" ""; done
    step_add S20 verify_existing "Check that the existing nodes copy the new slaves' logs" "" ""
  fi
  step_add S21 cleanup "Remove the backup files" "" ""
}

# ------------------------------------------------ R3 what an earlier node of the same name left

oldrec_nodes() {   # the nodes with OLDREC entries in the order they were checked (this server last), each once
  local e h seen=" "
  for e in "${OLDREC[@]}"; do h=${e%%$'\x1f'*}; [[ $seen == *" $h "* ]] || { seen+="$h "; echo "$h"; }; done
}
oldrec_role() { local e; for e in "${OLDREC[@]}"; do [ "${e%%$'\x1f'*}" = "$1" ] && { e=${e#*$'\x1f'}; echo "${e%%$'\x1f'*}"; return; }; done; }
oldrec_in_list() {   # oldrec_in_list <host> <db>: "'path','path'" of the rows OLDREC has there
  local e h role db x dir there rowp procs l=""
  for e in "${OLDREC[@]}"; do
    IFS=$'\x1f' read -r h role db x dir there rowp procs <<< "$e"
    [ "$h" = "$1" ] && [ "$db" = "$2" ] && [ -n "$rowp" ] && l+="${l:+,}'$rowp'"
  done
  printf '%s' "$l"
}
dba_pw_wipe() { local k; for k in "${!DBA_PW[@]}"; do DBA_PW[$k]=""; done; DBA_PW=(); }

# tty_csql <host> <db> <role> <sql>: csql on this server as dba against <db>@<host>: --sysadm, and --write-on-standby
# on a slave or replica (the manual's way to delete an applied position there). csql asks for the password only on a
# terminal (csql.c: interactive when stdin is a tty), so it runs under a pseudo terminal that script(1) opens. The
# password is typed once the prompt is there (getpass flushes what came before it), with echo off; it is never an
# argument, an environment variable or a file, and the prompt is not kept in the output. dba without a password
# gets no prompt. OUT: csql's output; RC 0 when csql ended, 1 not run or killed at a second prompt, 2 time out
TTY_CSQL_DIR=""
tty_csql() {
  local h=$1 db=$2 role=$3 sql=$4 acc=${5:-} lim=${6:-120} fl="--sysadm" u=dba cmd c out="" asked=0 end rfd wfd pid
  case $role in master|single) ;; *) fl="--sysadm --write-on-standby" ;; esac
  # with an account (the primary key check): that user, no --sysadm, reading only
  [ -n "$acc" ] && { fl=""; u=$acc; }
  # csql writes ./csql.err: a folder of the job's own
  TTY_CSQL_DIR="$JOB_DIR/csql"; mkdir -p "$TTY_CSQL_DIR" && chmod 700 "$TTY_CSQL_DIR"
  cmd="cd $(printf '%q' "$TTY_CSQL_DIR") || { echo 'ERROR: cannot enter the job folder for csql'; exit 1; }; stty -echo 2>/dev/null; exec env CUBRID_MSG_LANG=en_US $(printf '%q' "$CUBRID/bin/csql") $fl -u $(printf '%q' "$u") -t -c $(printf '%q' "$sql") $(printf '%q' "$db@$h")"
  coproc TTYC { SHELL=/bin/sh exec script -qec "$cmd" /dev/null 2>&1; }
  pid=$TTYC_PID
  # copies of the pipe ends: bash closes the coprocess's own when it reaps it, before the last output was read
  exec {rfd}<&"${TTYC[0]}" {wfd}>&"${TTYC[1]}"
  end=$((SECONDS + lim)); RC=0
  while :; do
    if IFS= read -r -N 1 -t 2 c <&"$rfd"; then out+=$c
    elif [ $? -le 128 ]; then break   # the end of its output
    fi
    if [ $asked = 0 ] && [[ $out == *"Enter Password"* ]]; then
      if [ -n "$acc" ]; then
        printf '%s\n' "${DB_ACC_PW[$db]:-}" >&"$wfd"
      else
        if [ -z "${DBA_PW[$db]+x}" ]; then out="csql asked for the dba password of $db, and none was given"; RC=1; break; fi
        # a line break would end the password early and give the rest to csql as input: not sent
        if [[ ${DBA_PW[$db]} == *$'\n'* ]]; then out="the dba password of $db has a line break: not used"; RC=1; break; fi
        printf '%s\n' "${DBA_PW[$db]}" >&"$wfd"
      fi
      asked=1 out=""
    elif [ $asked = 1 ] && [[ $out == *"Enter Password"* ]]; then
      out="csql asked for the password again"; RC=1; break
    fi
    [ $SECONDS -ge $end ] && { RC=2; out="no end in $lim s: ${out: -300}"; break; }
  done
  kill "$pid" 2>/dev/null
  exec {rfd}<&- {wfd}>&-
  wait "$pid" 2>/dev/null
  OUT=${out//$'\r'/}
  [ $RC = 0 ]
}
# csql_error <output>: its ERROR lines (the reason of a refused login or a failed statement), one line
csql_error() { one_line "$(printf '%s\n' "$1" | grep -E '^ERROR|rror|assword' | grep -v '^Time:' | head -3)" | cut -c1-300; }

# old_records_check: every database with an applied position to delete is logged in to first on each node (a wrong
# password stops here, before anything is removed), and the rows are kept in the job folder (old_records_removed)
# as they are. The table: _db_ha_apply_info where it exists (the engine's own name from 11.5), else db_ha_apply_info
# (asked, not taken from the version). No copylogdb or applylogdb may run on a folder to remove (checked again)
declare -A OR_TBL=()
st_old_records_check() {
  local h db l role ln rows n=0
  [ ${#OLDREC_DBS[@]} -eq 0 ] || command -v script >/dev/null 2>&1 || { fail no_pty_tool "this server has no script command (util-linux): csql cannot be given the dba password"; return 1; }
  : > "$JOB_DIR/old_records_removed" && chmod 600 "$JOB_DIR/old_records_removed"
  for h in $(oldrec_nodes); do
    role=$(oldrec_role "$h")
    local p=() e x dir there rowp procs hh rr dd
    for e in "${OLDREC[@]}"; do IFS=$'\x1f' read -r hh rr dd x dir there rowp procs <<< "$e"; [ "$hh" = "$h" ] && p+=("$dir"); done
    on_node "$h" 60 0 old_copies check "${p[@]}" || { fail old_records_failed "$h: cannot check the log copy folders: $(call_why)"; return 1; }
    if printf '%s\n' "$OUT" | grep -q '^PROC '; then
      fail old_records_in_use "$h: replication of the earlier node still runs on its log copy folder: $(one_line "$(printf '%s\n' "$OUT" | grep '^PROC ' | cut -c6-)" | cut -c1-300)"; return 1
    fi
    for db in "${D[@]}"; do
      l=$(oldrec_in_list "$h" "$db"); [ -n "$l" ] || continue
      # the table is told by the catalog, not by the error text of a missing class (the server writes that in its own
      # language): 11.5 has _db_ha_apply_info (db_ha_apply_info is its view), 11.4 db_ha_apply_info
      tty_csql "$h" "$db" "$role" "select 'LOGIN' from db_root; select 'ROW', t.* from db_ha_apply_info t where t.copied_log_path in ($l); select 'TBL', class_name from db_class where class_name in ('_db_ha_apply_info', 'db_ha_apply_info') and class_type = 'CLASS'"
      if [ "$RC" = 2 ]; then fail old_records_failed "$h: csql on $db did not end: $(one_line "$OUT" | cut -c1-200)"; return 1; fi
      if ! printf '%s\n' "$OUT" | grep -q '^LOGIN$'; then
        fail dba_login_failed "$h: the dba login to $db failed: $(csql_error "$OUT")"; return 1
      fi
      if printf '%s\n' "$OUT" | grep -qE $'^TBL\t\'?_db_ha_apply_info'; then OR_TBL[$h/$db]=_db_ha_apply_info
      elif printf '%s\n' "$OUT" | grep -qE $'^TBL\t\'?db_ha_apply_info'; then OR_TBL[$h/$db]=db_ha_apply_info
      else fail old_records_failed "$h: cannot tell the apply info table of $db: $(w=$(csql_error "$OUT"); printf '%s' "${w:-neither _db_ha_apply_info nor db_ha_apply_info is a table there}")"; return 1
      fi
      rows=$(printf '%s\n' "$OUT" | grep -c $'^ROW\t')
      n=$((n + rows))
      { printf '%s\n' "$OUT" | grep -m1 $'^.ROW.\t' | sed "s|^|HEAD\t$h\t$db\t|"
        printf '%s\n' "$OUT" | grep $'^ROW\t' | sed "s|^ROW|ROW\t$h\t$db|"; } >> "$JOB_DIR/old_records_removed"
      log "$h: dba login to $db ok (${OR_TBL[$h/$db]}), $rows applied position(s) of the earlier node to delete"
    done
  done
  JOB[old_records_tables]=$(for k in "${!OR_TBL[@]}"; do printf '%s=%s;' "$k" "${OR_TBL[$k]}"; done)
  job_write
  return 0
}

# old_records_remove <host>: the manual's order for that node: replication of the earlier node is not running (the
# node action refuses otherwise), its log copy folders are removed, then its applied positions are deleted and
# counted again (none may be left). Nothing of it is put back by a rollback: the rows and folders only stop
# replication of a node of that name (the rows as they were are in old_records_removed)
st_old_records_remove() {
  local h=$1 role db l t ln e hh rr dd x dir there rowp procs p=() before left res=""
  role=$(oldrec_role "$h")
  for e in "${OLDREC[@]}"; do IFS=$'\x1f' read -r hh rr dd x dir there rowp procs <<< "$e"; [ "$hh" = "$h" ] && p+=("$dir"); done
  on_node "$h" 120 0 old_copies remove "${p[@]}"
  local rm_rc=$RC
  while IFS= read -r ln; do
    case $ln in
      "REMOVED "*) printf 'FOLDER\t%s\t%s\n' "$h" "${ln#REMOVED }" >> "$JOB_DIR/old_records_removed"; log "$h: removed the folder ${ln#REMOVED }" ;;
      "NONE "*) log "$h: no folder ${ln#NONE }" ;;
    esac
  done <<< "$OUT"
  # N09.F20: no answer in time (a large folder): the removal may still go on there
  if [ "$rm_rc" -ne 0 ] && [ "$TIMED_OUT" = 1 ]; then fail old_records_failed "$h: no answer in 120 s while the log copy folders were removed: the removal may still run there; check ${p[*]} on $h before running again"; return 1; fi
  if [ "$rm_rc" -ne 0 ]; then fail old_records_failed "$h: the log copy folders were not all removed: $(w=$(one_line "$(printf '%s\n' "$OUT" | grep -E '^(RUNNING|FAILED) ')" | cut -c1-300); printf '%s' "${w:-$(call_why)}")"; return 1; fi
  res="$h:folder::$(printf '%s\n' "$OUT" | grep -c '^REMOVED ');"
  for db in "${D[@]}"; do
    l=$(oldrec_in_list "$h" "$db"); [ -n "$l" ] || continue
    t=${OR_TBL[$h/$db]:-}
    [ -n "$t" ] || { fail old_records_failed "$h: the apply info table of $db was not checked"; return 1; }
    tty_csql "$h" "$db" "$role" "select 'BEFORE', count(*) from $t where copied_log_path in ($l); delete from $t where copied_log_path in ($l); select 'LEFT', count(*) from $t where copied_log_path in ($l)"
    before=$(printf '%s\n' "$OUT" | awk -F'\t' '$1 == "BEFORE" { print $2 }')
    left=$(printf '%s\n' "$OUT" | awk -F'\t' '$1 == "LEFT" { print $2 }')
    if [ "$RC" != 0 ] || [ -z "$before" ] || [ "$left" != 0 ]; then
      fail old_records_failed "$h: the applied positions of $db were not deleted (before ${before:-?}, left ${left:-?}): $(csql_error "$OUT")"; return 1
    fi
    res+="$h:row:$db:$before;"
    log "$h: deleted $before applied position(s) of the earlier node from $t in $db"
  done
  JOB[old_records_result]+=$res
  job_write
  # the last node: the passwords are not needed any more
  [ "$h" = "$(oldrec_nodes | tail -1)" ] && dba_pw_wipe
  return 0
}

run_step() {   # run_step <index>
  local i=$1 id=${S_ID[$1]} h=${S_NODE[$1]} db=${S_DB[$1]} no=$(( $1 + 1 )) role=""
  local k
  for k in "${!NEW_HOST[@]}"; do [ "${NEW_HOST[$k]}" = "$h" ] && role=${NEW_ROLE[$k]}; done
  case $id in
    precheck) st_precheck ;;
    preflight_server|preflight_new) st_preflight "$h" ;;
    node_check_existing|node_check_new)
      if [[ " ${EX_HOST[*]} " == *" $h "* ]]; then st_node_check "$h" existing ""; else st_node_check "$h" new "$role"; fi ;;
    convert_stop) st_convert_stop "$no" ;;
    convert_config) st_convert_config "$no" ;;
    convert_restart) st_convert_restart "$no" ;;
    convert_verify) st_convert_verify ;;
    convert_start_others) st_convert_start_others "$no" ;;
    new_config) st_new_config "$no" "$h" "$role" ;;
    backup) st_backup "$no" "$db" ;;
    send_backup) st_send_backup "$no" "$h" "$db" ;;
    keep_old_db) st_keep_old "$no" "$h" "$db" ;;
    restore) st_restore "$no" "$h" "$db" ;;
    first_copylog|full_first_copylog) st_first_copylog "$no" "$h" "$db" ;;
    new_ha_start_slave|new_ha_start_replica) st_new_ha_start "$no" "$h" ;;
    peer_repl_start) st_peer_repl_start "$no" "$h" ;;
    existing_config) st_existing_config "$no" "$h" ;;
    existing_reload) st_existing_reload "$no" "$h" ;;
    full_master_server) st_full_master_server "$no" ;;
    existing_repl_start) st_existing_repl_start "$no" "$h" ;;
    full_stop) st_full_stop "$no" "$h" ;;
    full_start_master) st_full_start_master "$no" ;;
    full_start_new) st_new_ha_start "$no" "$h" bg ;;
    full_wait_master) st_full_wait_master ;;
    full_start_existing) st_full_start_existing "$no" "$h" ;;
    full_rest) st_full_rest "$no" "$h" ;;
    verify) st_verify "$no" "$h" ;;
    verify_existing) st_verify_existing ;;
    nodes_seen) st_nodes_seen ;;
    cleanup) st_cleanup ;;
    old_records_check) st_old_records_check ;;
    old_records_remove) st_old_records_remove "$h" ;;
    *) fail internal "unknown step $id" ;;
  esac
}

# ------------------------------------------------ the master stays the same server

# Taken before the backup (S9), compared after the first log copies (before S15) and before the existing nodes are
# changed (S17): a failover or a restart of the master in between would leave the new nodes copying from a server
# that is no longer the one the backup came from.
MSNAP=""
master_state() {   # sets MSTATE: "<db> <mode> <pid> <pid start>" lines of the master
  local m p
  on_node "$MASTER_HOST" 120 0 mode "${D[@]}" || return 1
  m=$OUT
  on_node "$MASTER_HOST" 60 0 server_pids "${D[@]}" || return 1
  p=$OUT
  MSTATE=$(local db; for db in "${D[@]}"; do
    printf '%s %s %s\n' "$db" "$(printf '%s\n' "$m" | awk -v d="$db" '$1 == d { print $2 }')" \
      "$(printf '%s\n' "$p" | awk -v d="$db" '$1 == d { print $2, $3 }')"
  done)
}
master_guard() {   # master_guard <index>: before S9 record, before the first S15 and the first S17 compare
  local id=${S_ID[$1]} prev=""
  [ "$1" -gt 0 ] && prev=${S_ID[$(($1 - 1))]}
  case $id in
    backup) [ -n "$MSNAP" ] && return 0 ;;
    # the new slaves and then the new replicas are one S15: before the first of them only
    new_ha_start_slave|new_ha_start_replica) [[ $prev == new_ha_start_* ]] && return 0; [ -n "$MSNAP" ] || return 0 ;;
    existing_config) [ "$prev" = "$id" ] && return 0; [ -n "$MSNAP" ] || return 0 ;;
    *) return 0 ;;
  esac
  # a busy server can answer changemode with "unknown" once: read up to 5 times, 3 s apart, before deciding
  local try
  for try in 1 2 3 4 5; do
    # M26: a state that could not be read is not a change of the master: the cause of the read is told
    if ! master_state; then
      local mcode=precheck_failed
      if [ "$TIMED_OUT" = 1 ] || [ "$UNSENT_NO_ANSWER" = 1 ]; then mcode=no_answer
      elif [ "$CONN_LOST" = 1 ]; then mcode=connection_lost
      elif [ "$NO_RESULT" = 1 ]; then mcode=ssh_failed
      fi
      fail "$mcode" "$MASTER_HOST: cannot read the state of the master: $(call_why)"; return 1
    fi
    if [ "$id" = backup ]; then
      printf '%s\n' "$MSTATE" | awk '$2 != "active" || $3 == "none" { bad = 1 } END { exit !bad }' || break
    else
      [ "$MSTATE" != "$MSNAP" ] || break
    fi
    [ $try -lt 5 ] && sleep 3
  done
  if [ "$id" = backup ]; then
    if printf '%s\n' "$MSTATE" | awk '$2 != "active" || $3 == "none" { bad = 1 } END { exit !bad }'; then
      fail master_changed "$MASTER_HOST is not the active master of every database: $(one_line "$MSTATE")"; return 1
    fi
    MSNAP=$MSTATE; JOB[master_state]=$(one_line "$MSTATE"); job_write
    log "master state: $(one_line "$MSTATE")"
    return 0
  fi
  if [ "$MSTATE" != "$MSNAP" ]; then
    fail master_changed "the master changed since the backup (failover or restart): before $(one_line "$MSNAP"), now $(one_line "$MSTATE")"
    return 1
  fi
}

# ------------------------------------------------ stop report (failure or cancel without an undo)

# changes: what the job changed so far, read from the undo log, one line per change in order:
# "node<TAB>stage<TAB>step<TAB>kind<TAB>path<TAB>detail" (kind: file, folder, process)
write_changes() {   # write_changes <failed step no>
  local out="$JOB_DIR/changes" tmp="$JOB_DIR/changes.tmp" line n step h kind args a kk pp dd
  : > "$tmp" || return 1
  [ -s "$UNDO" ] || { mv -f "$tmp" "$out" && status_json_write "$JOB_DIR"; return 0; }
  while IFS= read -r line; do
    IFS=$'\t' read -r _ n step h kind args <<< "$line"
    IFS=$'\t' read -ra a <<< "$args"
    case $kind in
      undo_file) kk=file pp=${a[0]} dd="changed or created (the content before, if any: ${a[0]}.bak.${a[1]})" ;;
      remove) kk=folder pp=${a[0]} dd="created by this job (backup, received files or a log copy)" ;;
      rmdir_empty) kk=folder pp=${a[0]} dd="created by this job if it was missing" ;;
      move_back) kk=folder pp=${a[0]} dd="the content before, if there was any, was moved to ${a[1]}" ;;
      clear) kk=folder pp=${a[1]} dd="database files restored here" ;;
      server_start) kk=process pp="${a[*]}" dd="database server stopped (it ran before)" ;;
      server_stop) kk=process pp="${a[*]}" dd="database server started" ;;
      ha_stop) kk=process pp=heartbeat dd="HA started on this node" ;;
      master_start) kk=process pp=cub_master dd="stopped (it ran before)" ;;
      reload) kk=process pp=heartbeat dd="settings reloaded into the running heartbeat" ;;
      group_start) kk=process pp="HA group" dd="full restart: the nodes were stopped and started from the old master (undo: every node that runs HA stops, replicas first and the old master last, then all start from the old master; a second service interruption when the group runs)" ;;
      repl) kk=process pp="replication from ${a[1]}" dd="started" ;;
      *) kk=other pp="${a[*]}" dd=$kind ;;
    esac
    # S11 records how to bring back cub_master and the other databases ahead of time (they stop at S15)
    local eff=$step
    if [ "${S_ID[$((step - 1))]:-}" = new_config ] && { [ "$kind" = master_start ] || [ "$kind" = server_start ]; }; then
      local j started=0
      for j in "${!S_ID[@]}"; do
        if [[ ${S_ID[$j]} == new_ha_start_* ]] && [ "${S_NODE[$j]}" = "$h" ] && [ "${S_STATE[$j]}" != pending ]; then started=1; eff=$((j + 1)); fi
      done
      [ $started = 1 ] || continue
    fi
    if [ "$eff" = "$1" ]; then
      if [ "$n" -gt "$ANSWERED_N" ] && [ "$LAST_NOT_SENT" = 1 ]; then dd+=" (not started: the command was not sent)"
      elif [ "$n" -gt "$ANSWERED_N" ]; then dd+=" (may not have happened: no answer came back)"
      else dd+=" (may be incomplete: the job stopped in this step)"
      fi
    fi
    printf '%s\t%s\t%s\t%s\t%s\t%s\n' "$h" "${S_STAGE[$((step - 1))]:-}" "${S_ID[$((step - 1))]:-}" "$kk" "$pp" "$(one_line "$dd")" >> "$tmp"
  done < <(grep '^U' "$UNDO")
  mv -f "$tmp" "$out" && status_json_write "$JOB_DIR"
}

# report_stop <index of the step where the job stopped>: what failed, where, and what to do; nothing is undone
fill_fail() {   # fill_fail <index>: the step, node, command and last output line of a stop (or a refusal)
  local i=$1 last
  JOB[fail_no]=$((i + 1)); JOB[fail_stage]=${S_STAGE[$i]:-}; JOB[fail_step]=${S_ID[$i]:-}; JOB[fail_node]=${S_NODE[$i]:-}
  JOB[fail_command]="" JOB[fail_stderr]=""
  if [ "${S_STATE[$i]}" = failed ] && [ -n "$LAST_ACTION" ]; then
    JOB[fail_command]=$(last_cmd)
    [ -n "${JOB[fail_node]}" ] || JOB[fail_node]=${LAST_ACTION%% *}
    last=$(printf '%s\n' "$OUT" | grep -v '^[[:space:]]*$' | grep -v '^@@' | tail -1 | cut -c1-300)
    JOB[fail_stderr]=$last
  fi
  [ -n "${JOB[fail_node]}" ] || JOB[fail_node]=$L
  JOB[error_action]=$(action_for "$FAIL_CODE")
}
report_stop() {
  local i=$1
  fill_fail "$i"
  JOB[undone]=no
  : > "$JOB_DIR/maybe_running"
  if { [ "${STOP_BLOCKED:-0}" = 1 ] && [ "${LAST_ACTION#* }" != watch ]; } || { [ "$TIMED_OUT" = 1 ] && may_still_run "${LAST_ACTION#* }"; }; then
    printf '%s\t%s\t%s\n' "${LAST_ACTION%% *}" "${LAST_ACTION#* }" \
      "$(one_line "no result came back; check on the node whether it still runs: $(last_cmd)")" > "$JOB_DIR/maybe_running"
    # the next plan or run on that node checks it first (earlier_busy)
    lost_add "${LAST_ACTION%% *}" "$(last_call)"
  fi
  write_changes "$((i + 1))"
  job_write
  log "stopped at step $((i + 1)) ${S_ID[$i]:-} [${S_NODE[$i]:-}]: $FAIL_CODE: $FAIL_MSG (nothing undone; changes so far in $JOB_DIR/changes)"
}

# ------------------------------------------------ rollback

# out_cause <output>: the last line that says why ("execv: Permission denied"), then the CUBRID command that failed
# ("++ cubrid heartbeat start: fail"); the echoed commands ("@ ...") are skipped
out_cause() {
  local l c
  l=$(printf '%s\n' "$1" | grep -v '^[[:space:]]*$' | grep -v '^@' | grep -v '^++ .*: \(fail\|success\)$' | tail -1)
  c=$(printf '%s\n' "$1" | grep '^++ .*: fail$' | tail -1)
  if [ -n "$l" ] && [ -n "$c" ]; then printf '%s (%s)' "$l" "$c"; else printf '%s' "${l:-$c}"; fi
}

# U25: the files a job changed are compared at the start of a rollback with what the job left there (rec_hashes), so a
# change made after the job is not lost without being seen (changed_after_job)
declare -A KEEP_CHANGED=()   # rollback --overwrite-changed: "host:path" kept as <path>.changed.<KEEP_TAG> first
KEEP_TAG="" RB_CHANGED=()

# rec_hashes <step no>: after a step finished, the sha256 of each file it changed (its undo_file lines) as H lines of
# the undo log. A failed call only loses the comparison for those files
rec_hashes() {
  local s=$1 w n st h kind p rest
  local -A by=()
  while IFS=$'\t' read -r w n st h kind p rest; do
    [ "$w" = U ] && [ "$st" = "$s" ] && [ "$kind" = undo_file ] && by[$h]+="$p"$'\n'
  done < "$UNDO"
  for h in "${!by[@]}"; do
    local ps=()
    mapfile -t ps < <(printf '%s' "${by[$h]}" | sort -u)
    on_node "$h" 60 0 sha_files "${ps[@]}" || { log "$h: the files of step $s could not be hashed (a rollback does not compare them): $(call_why)"; continue; }
    while read -r w n p; do [ "$w" = SHA ] && printf 'H\t%s\t%s\t%s\t%s\n' "$s" "$h" "$n" "$p" >> "$UNDO"; done <<< "$OUT"
  done
  return 0
}

# rb_changed: the files to be put back that differ now from what the job left: "host:path" in RB_CHANGED. Compared
# only where the step that last changed the file (its last undo_file line not yet undone) finished and left its sha256
rb_changed() {
  RB_CHANGED=()
  local w n st h kind p tag k sum b
  local -A last=() ltag=() want=() by=()
  while IFS=$'\t' read -r w n st h kind p tag; do
    [ "$w" = U ] && [ "$kind" = undo_file ] || continue
    grep -qx "D"$'\t'"$n" "$UNDO" && continue
    is_abandoned "$h" && continue
    last["$h"$'\t'"$p"]=$st ltag["$h"$'\t'"$p"]=$tag
  done < "$UNDO"
  for k in "${!last[@]}"; do
    h=${k%%$'\t'*} p=${k#*$'\t'}
    sum=$(awk -F'\t' -v s="${last[$k]}" -v h="$h" -v p="$p" '$1 == "H" && $2 == s && $3 == h && $5 == p { v = $4 } END { print v }' "$UNDO")
    [ -n "$sum" ] || continue
    want[$k]=$sum; by[$h]+="$p"$'\t'"${ltag[$k]}"$'\n'
  done
  for h in "${!by[@]}"; do
    local ps=()
    while IFS=$'\t' read -r p tag; do [ -n "$p" ] && ps+=("$p" "$tag"); done <<< "${by[$h]}"
    on_node "$h" 60 0 undo_sha "${ps[@]}" || { log "$h: the files could not be compared with what the job left: $(call_why)"; continue; }
    while read -r w sum b p; do
      # a file with no copy to put back (a finished job dropped them) is not touched by the rollback
      [ "$w" = SHA ] && [ "$b" = yes ] || continue
      [ "$sum" = "${want[$h$'\t'$p]:-}" ] || RB_CHANGED+=("$h:$p")
    done <<< "$OUT"
  done
  [ ${#RB_CHANGED[@]} -eq 0 ] || log "changed after the job: ${RB_CHANGED[*]}"
  return 0
}

undo_one() {   # undo_one <host> <kind> [args...] ; 0 when it is back
  local h=$1 kind=$2
  shift 2
  case $kind in
    undo_file)
      if [ -n "${KEEP_CHANGED[$h:$1]:-}" ]; then
        # the first undo of that file (the newest line): what is there now is kept first
        on_node "$h" 120 0 undo_file "$1" "$2" "$KEEP_TAG" || return 1
        unset "KEEP_CHANGED[$h:$1]"
        [[ $OUT == *"KEPT "* ]] && JOB[changed_kept]+="${JOB[changed_kept]:+ }$h:$1.changed.$KEEP_TAG"
        return 0
      fi
      on_node "$h" 120 0 undo_file "$@" ;;
    remove) on_node "$h" 600 0 remove "$@" ;;
    rmdir_empty) on_node "$h" 60 0 rmdir_empty "$@" ;;
    move_back) on_node "$h" 600 0 move_back "$@" ;;
    clear) on_node "$h" 600 0 clear "$@" ;;
    server_start) [ $# -eq 0 ] && return 0; start_cmd "$h" "$(join_by , "$@")" server_ensure "$@" ;;
    server_stop) on_node "$h" 600 0 server_stop_ensure "$@" ;;
    ha_stop) on_node "$h" 600 0 ha_stop ;;
    master_start) on_node "$h" 120 0 master_start ;;
    reload) on_node "$h" 300 0 reload_ensure ;;
    group_start) group_start "$@" ;;
    repl) if [ "$1" = stop ]; then on_node "$h" 300 0 repl_stop_ensure "$2"; else on_node "$h" 300 0 repl "$@"; fi ;;
    *) OUT="unknown undo $kind"; return 1 ;;
  esac
}

# node_quiet <host>: none of the commands that ran on that node when its connection broke still runs (sets BUSY_NOTE,
# BUSY_REASON and BUSY_CMD). Why it could not tell (BUSY_REASON): connection_gone (the job's shared connection to the
# node is gone and the check was not sent: the job cannot log in again, the passwords are not kept), no_answer (sent,
# no answer in time), still_running (the node answered: the command still runs there)
node_quiet() {
  local h=$1 e eh act rest list=() av=()
  BUSY_NOTE="" BUSY_REASON="" BUSY_CMD=""
  IFS=';' read -ra list <<< "${JOB[lost_actions]:-}"
  for e in "${list[@]}"; do
    read -r eh act rest <<< "$e"
    [ "$eh" = "$h" ] || continue
    read -ra av <<< "$rest"
    on_node "$h" 60 0 busy "$act" "${av[@]}"
    if [ "$RC" -ne 0 ]; then
      BUSY_CMD="$act ${av[*]}"
      if [ "$LAST_NOT_SENT" = 1 ] && [ "$CONN_LOST" = 1 ]; then BUSY_NOTE="the connection to $h is gone" BUSY_REASON=connection_gone
      elif [ "$NO_RESULT" = 1 ] || [ "$TIMED_OUT" = 1 ]; then BUSY_NOTE="no answer" BUSY_REASON=no_answer
      elif printf '%s\n' "$OUT" | grep -q '^BUSY'; then
        BUSY_NOTE="$act still runs there: $(printf '%s\n' "$OUT" | grep '^BUSY' | head -1 | cut -c6-200)" BUSY_REASON=still_running
        BUSY_CMD=${BUSY_NOTE#* still runs there: }
      else
        # the node answered but the check itself failed or was refused: whether the command runs is not known
        BUSY_NOTE="the check of $act failed there: $(one_line "$OUT" | cut -c1-200)" BUSY_REASON=check_failed
      fi
      return 1
    fi
  done
  return 0
}

# the promotion steps (convert_*) are undone only with --rollback-convert, unless the promotion itself failed
CONVERT_LAST=0 RB_DONE_N=0
rollback_all() {
  IN_ROLLBACK=1
  rb_trap
  local ls0=${JOB[left_starting]:-} cancelled=0
  JOB[rollback_stopped_step]="" JOB[rollback_stopped_node]="" JOB[rollback_remaining]="" JOB[rollback_left_starting]=""
  job_set phase rollback
  log "rolling back"
  [ -s "$UNDO" ] || { log "nothing to undo"; return 0; }
  local lines=() line n step h kind args unrestored="" blocked=0
  # when a node does not answer an undo (time limit, lost connection, helper error), its later lines are not tried
  # in this run: they are left for a later rollback. A timeout, or a lost connection under a command that may still
  # run, also blocks (I6). Other failures are marked and the node's later lines still run (the undo forms of repl
  # stop, reload and server stop succeed when there is nothing left to do, so a second rollback can finish).
  local -A dead=() checked=() held=() filefail=()
  # nodes whose connection broke under a command (this run or the job being undone): checked before their first undo
  local lost_before=${JOB[lost_nodes]:-}
  [ "$CONVERT_LAST" -gt 0 ] || CONVERT_LAST=$(awk -F'\t' '$1 == "C" { v = $2 } END { print v + 0 }' "$UNDO")
  # M15: the C line could not be written: the job file says where the promotion ended too
  [ "$CONVERT_LAST" -gt 0 ] || { [[ ${JOB[convert_last]:-} =~ ^[0-9]+$ ]] && CONVERT_LAST=${JOB[convert_last]}; }
  mapfile -t lines < <(grep '^U' "$UNDO")
  # The rollback puts each file back once, with the copy taken before the job's first change to it (later changes of
  # the same file are covered by it), and runs the other undo actions in fixed phases, not one line after another
  # backwards: STOP what the job started (HA, replication, databases), CLEAN what it made or moved on disk while the
  # job's files are still in place (the node checks a folder against them, e.g. the copy-log base in cubrid_ha.conf),
  # FILES back, START again (the HA group from the old master, a reload, the databases that ran before). Within a phase the lines
  # keep the backwards order they were recorded in (a folder before its parent, the restored database before the old
  # one moves back). The loop below runs "lines" from the end, so the phase order is built and then reversed.
  local -A SUP=() SUPSTEP=() firstf=()
  local ord=() ph j f0 key fn fstep fh fkind fargs
  rb_phase() { case $1 in ha_stop|server_stop|repl|master_down) echo STOP ;; undo_file) echo FILES ;; remove|rmdir_empty|move_back|clear) echo CLEAN ;; *) echo START ;; esac; }
  for (( j=0; j<${#lines[@]}; j++ )); do
    IFS=$'\t' read -r _ fn fstep fh fkind fargs <<< "${lines[$j]}"
    [ "$fkind" = undo_file ] || continue
    # only among the lines this rollback runs: not done before, and not the promotion's when it stays
    grep -qx "D"$'\t'"$fn" "$UNDO" && continue
    [ "$CONVERT_LAST" -gt 0 ] && [ "$fstep" -le "$CONVERT_LAST" ] && [ "$ROLLBACK_CONVERT" = 0 ] && continue
    key="$fh|${fargs%%$'\t'*}"
    if [ -z "${firstf[$key]:-}" ]; then firstf[$key]=$fn; else SUP[${firstf[$key]}]+=" $fn"; SUPSTEP[$fn]=$fstep; fi
  done
  for ph in STOP CLEAN FILES START; do
    for (( j=${#lines[@]}-1; j>=0; j-- )); do
      IFS=$'\t' read -r _ fn fstep fh fkind fargs <<< "${lines[$j]}"
      [ "$(rb_phase "$fkind")" = "$ph" ] || continue
      [ -n "${SUPSTEP[$fn]:-}" ] && continue
      ord+=("${lines[$j]}")
    done
  done
  lines=(); for (( j=${#ord[@]}-1; j>=0; j-- )); do lines+=("${ord[$j]}"); done
  local i
  for (( i=${#lines[@]}-1; i>=0; i-- )); do
    IFS=$'\t' read -r _ n step h kind args <<< "${lines[$i]}"
    grep -qx "D"$'\t'"$n" "$UNDO" && continue
    if [ "$CONVERT_LAST" -gt 0 ] && [ "$step" -le "$CONVERT_LAST" ] && [ "$ROLLBACK_CONVERT" = 0 ]; then
      continue
    fi
    local IFS_SAVE=$IFS
    IFS=$'\t'; read -ra a <<< "$args"; IFS=$IFS_SAVE
    if is_abandoned "$h"; then
      JOB[abandoned_actions]+="$h $kind ${args//$'\t'/ };"
      if [ ${#S_ID[@]} -ge "$step" ]; then step_set $((step - 1)) abandoned "$h: not undone (the node was abandoned)"; fi
      continue
    fi
    # a cancel (D21): this line and the ones after it are left for the next rollback
    if [ "$RB_CANCEL" = 1 ]; then
      [ "$cancelled" = 1 ] || { cancelled=1; RB_STOP_NODE=$h; RB_STOP_STEP=${S_TITLE[$((step - 1))]:-undo of $kind}; log "rollback cancelled before the undo of $kind on $h"; }
      unrestored+="$h $kind ${args//$'\t'/ };"
      if [ ${#S_ID[@]} -ge "$step" ]; then step_set $((step - 1)) rollback_not_tried "$h: not tried (the rollback was cancelled)"; fi
      continue
    fi
    if [ -n "${dead[$h]:-}" ]; then
      unrestored+="$h $kind ${args//$'\t'/ };"
      # not tried (on hold): the next rollback tries it; rollback_failed is kept for an undo that was tried and failed
      if [ ${#S_ID[@]} -ge "$step" ]; then step_set $((step - 1)) rollback_not_tried "$h: not tried (${dead[$h]})"; fi
      continue
    fi
    # the undo in hand, for a rollback that is killed (the job file says what it was undoing)
    JOB[step_no]=$step JOB[step_name]="undo of $kind on $h"; job_write
    # the nodes checked first: this line's node, and for group_start (it stops and starts every node of the group)
    # every node whose connection broke under a command
    local qn=() qh qok=1 qnote=""
    if [ "$kind" = group_start ]; then for qh in $lost_before "${!held[@]}"; do [[ " ${qn[*]} " == *" $qh "* ]] || qn+=("$qh"); done
    elif [[ " ${lost_before} " == *" $h "* ]]; then qn=("$h")
    fi
    for qh in "${qn[@]}"; do
      # checked already: only a node where a command may still run holds this line back (another failure there does not)
      [ -z "${checked[$qh]:-}" ] || { [ -z "${held[$qh]:-}" ] || { qok=0; qnote=${qnote:-${dead[$qh]}}; }; continue; }
      checked[$qh]=1
      if node_quiet "$qh"; then
        # checked: nothing from before the broken connection runs there any more
        local ln="" x en="" e2
        for x in ${JOB[lost_nodes]:-}; do [ "$x" = "$qh" ] || ln+="${ln:+ }$x"; done
        IFS=';' read -ra e2 <<< "${JOB[lost_actions]:-}"
        for x in "${e2[@]}"; do [ -n "$x" ] && [ "${x%% *}" != "$qh" ] && en+="$x;"; done
        JOB[lost_nodes]=$ln; JOB[lost_actions]=$en; job_write
      else
        blocked=1; dead[$qh]="$BUSY_NOTE"; held[$qh]=1; qok=0; qnote=${qnote:-$BUSY_NOTE}
        # the first node that blocks is the one reported (blocked_node, the note)
        [ -n "$RB_BLOCK_NODE" ] || { RB_NOTE="undoing stopped on $qh: $BUSY_NOTE"; RB_BLOCK_NODE=$qh RB_BLOCK_CMD=$BUSY_CMD RB_BLOCK_REASON=$BUSY_REASON; }
      fi
    done
    # group_start restarts every node with the files it finds there: not while a node of the group has a file that was
    # not put back (its undo failed, or its lines were not tried after a failure there): left for the next rollback
    # (a run that failed before the first node stopped: group_start has nothing to do, nothing is held)
    if [ "$kind" = group_start ] && [ "$qok" = 1 ] && [ -n "${JOB[full_down_at]:-}" ]; then
      local gs
      for gs in "${a[@]:1}"; do
        qh=${gs%%/*}
        is_abandoned "$qh" && continue
        if [ -n "${dead[$qh]:-}" ] || [ -n "${filefail[$qh]:-}" ]; then
          qok=0; qnote="the setting files of $qh were not all put back: the HA group is not started with them"
          RB_FAILS+="${RB_FAILS:+; }$qh: group_start not tried ($qnote)"
          [ -n "$RB_FAIL_NODE" ] || { RB_FAIL_NODE=$qh RB_FAIL_CMD="group_start" RB_FAIL_OUT=$qnote; }
          log "rollback: group_start left for the next rollback: $qnote"
          break
        fi
      done
    fi
    if [ "$qok" = 0 ]; then
      unrestored+="$h $kind ${args//$'\t'/ };"
      if [ ${#S_ID[@]} -ge "$step" ]; then step_set $((step - 1)) rollback_not_tried "$h: not tried ($qnote)"; fi
      continue
    fi
    # an undo that calls fail() (group_start) does not replace the job's own failure
    local fc=$FAIL_CODE fm=$FAIL_MSG ud
    FAIL_MSG="" CANCEL_ACTED=0
    rb_begin
    if undo_one "$h" "$kind" "${a[@]}"; then
      FAIL_CODE=$fc FAIL_MSG=$fm RB_DONE_N=$(( RB_DONE_N + 1 ))
      printf 'D\t%s\n' "$n" >> "$UNDO"
      # the later changes of that file are covered by this copy from before the job
      local sx
      for sx in ${SUP[$n]:-}; do
        printf 'D\t%s\n' "$sx" >> "$UNDO"
        if [ ${#S_ID[@]} -ge "${SUPSTEP[$sx]}" ] && [ "${S_STATE[$((SUPSTEP[$sx] - 1))]}" != rollback_failed ] && [ "${S_STATE[$((SUPSTEP[$sx] - 1))]}" != rollback_not_tried ]; then step_set $((SUPSTEP[$sx] - 1)) rolled_back; fi
      done
      if [ ${#S_ID[@]} -ge "$step" ] && [ "${S_STATE[$((step - 1))]}" != rollback_failed ] && [ "${S_STATE[$((step - 1))]}" != rollback_not_tried ]; then step_set $((step - 1)) rolled_back; fi
    elif [ "$RB_CANCEL" = 1 ] && [ "$CANCEL_ACTED" = 1 ]; then
      # cancelled in that undo (a start it waited for was ended): left for the next rollback, not a failure. A call
      # of the cancel itself that got no answer (bg_kill: left_starting <node>:unknown, a stop) does not make it one
      FAIL_CODE=$fc FAIL_MSG=$fm
      [ "$cancelled" = 1 ] || { cancelled=1; RB_STOP_NODE=${GS_FAIL_NODE:-$h}; RB_STOP_STEP=${S_TITLE[$((step - 1))]:-undo of $kind}; log "rollback cancelled during the undo of $kind on $h"; }
      unrestored+="$h $kind ${args//$'\t'/ };"
      if [ ${#S_ID[@]} -ge "$step" ]; then step_set $((step - 1)) rollback_not_tried "$h: cancelled while it was undone"; fi
      GS_FAIL_NODE="" GS_FAIL_CMD=""
    else
      ud=$FAIL_MSG; FAIL_CODE=$fc FAIL_MSG=$fm
      [ -n "$ud" ] || ud=$(out_cause "$OUT")
      jd_full && ud="the job's folder cannot be written (its disk is full or read-only): $ud"
      ud=$(one_line "$ud" | cut -c1-300)
      # M02: group_start acts on every node; the node it failed on is the one to look at (not the old master's line)
      local fh=$h fcmd="$kind ${args//$'\t'/ }"
      if [ "$kind" = group_start ] && [ -n "$GS_FAIL_NODE" ]; then fh=$GS_FAIL_NODE fcmd="group_start: $GS_FAIL_CMD"; fi
      # what failed, for the report (rollback_incomplete): the first failure is the one shown with its node
      RB_FAILS+="${RB_FAILS:+; }$fh: $fcmd (${ud:-no output})"
      [ -n "$RB_FAIL_NODE" ] || { RB_FAIL_NODE=$fh RB_FAIL_CMD=$fcmd RB_FAIL_OUT=$ud; }
      unrestored+="$h $kind ${args//$'\t'/ };"
      if [ "$TIMED_OUT" = 1 ] || [ "$NO_RESULT" = 1 ]; then
        lost_add "$fh" "$(last_call)"
      fi
      if [ "$TIMED_OUT" = 1 ] || { [ "$NO_RESULT" = 1 ] && [ "$MAY_HAVE_RUN" = 1 ] && may_still_run "${LAST_ACTION#* }"; } \
        || { [ "$CONN_LOST" = 1 ] && [ "${LAST_ACTION#* }" = watch ]; }; then
        blocked=1; dead[$h]="no answer to an earlier undo"; dead[$fh]=${dead[$h]}; held[$fh]=1
        if [ -z "$RB_BLOCK_NODE" ]; then
          RB_NOTE="undoing stopped on $fh: $fcmd did not finish in time or the connection broke"
          # the job folder full (U15): the wait for it stopped (RB_JD_FULL: the advice says so)
          jd_full && { RB_JD_FULL=1; RB_NOTE="undoing stopped on $fh: the job's folder cannot be written (the disk of $JOB_DIR is full or read-only), so $fcmd could not be followed"; }
          RB_BLOCK_NODE=$fh RB_BLOCK_CMD=$(last_cmd) RB_BLOCK_REASON=no_answer
          # the job's connection to that node is gone (M-03): the rollback needs the passwords again there
          [ "$CONN_LOST" = 1 ] && RB_BLOCK_REASON=connection_gone
        fi
      elif [ "$NO_RESULT" = 1 ]; then dead[$h]="no answer to an earlier undo"; dead[$fh]=${dead[$h]}
      else
        # the undo forms are idempotent: a stop that fails means something still runs there, and the node's later
        # lines (remove, clear, move_back) would act under it
        case $kind in ha_stop|server_stop|repl|master_down) dead[$h]="$kind failed: something may still run" ;; esac
      fi
      # a setting file not put back holds group_start (it would start that node with the job's file)
      [ "$kind" = undo_file ] && filefail[$fh]=1
      # any other failure is only marked: the node's later lines (the setting files above all) still run
      if [ ${#S_ID[@]} -ge "$step" ]; then step_set $((step - 1)) rollback_failed "$(one_line "$OUT")"; fi
      log "could not undo on $fh: $fcmd ($OUT)"
      GS_FAIL_NODE="" GS_FAIL_CMD=""
    fi
  done
  JOB[unrestored]=$unrestored
  [ -z "$unrestored" ] && JOB[kept]=""
  if [ "$cancelled" = 1 ]; then
    # what is left (";" between the undo lines) and what the ended starts left booting in this rollback
    local lsr=${JOB[left_starting]:-}
    [ -n "$ls0" ] && lsr=${lsr#"$ls0"} && lsr=${lsr#;}
    JOB[rollback_stopped_step]=$RB_STOP_STEP JOB[rollback_stopped_node]=$RB_STOP_NODE
    JOB[rollback_remaining]=${unrestored%;} JOB[rollback_left_starting]=$lsr
  fi
  job_write
  [ "$blocked" = 1 ] && return 2
  [ "$cancelled" = 1 ] && return 3
  [ -z "$unrestored" ]
}

# ------------------------------------------------ plan output (JSON)

json_str() {
  local s=$1
  s=${s//\\/\\\\}; s=${s//\"/\\\"}; s=${s//$'\n'/\\n}; s=${s//$'\t'/\\t}; s=${s//$'\r'/}
  printf '"%s"' "$s"
}
# the failures that the automatic rollback leaves alone (status auto_rollback_note, plan auto_rollback.not_undone)
AR_STALLED_WHY="master_start_stalled: another node tried to become the master while the old master was starting after the full restart; undoing would start the other nodes first and one of them would become the master, so the job stops there"
AR_STATE_WHY="state_write_failed: the job's folder on this server cannot be written (its disk is full or read-only), and the undo log is kept there too; nothing is undone until there is room again"
AR_CHANGED_WHY="changed_after_job: a file the job changed was changed again after it; putting back the copy from before the job would lose that change, so the user decides (rollback with overwrite_changed)"
AR_BLOCKED_WHY="no_response or a lost connection under a command that may still run on a node: nothing is undone on top of it (rollback_blocked) until the command has ended there"
AR_GONE_WHY="connection_gone: the connection to a node broke during the job, and the automatic rollback cannot log in to that node again (the passwords are used once for the logins and not kept): if that node has changes to undo, the other nodes are undone and that node waits for a rollback with the passwords (rollback_blocked); the restart of the HA group from the old master (it stops and starts every node) waits as well, so a group stopped by the job stays stopped until then (group_down)"
# auto_rollback_json: the plan's view of the automatic rollback (run with auto_rollback=yes)
auto_rollback_json() {
  local grp=false why
  [ "$FULL_RESTART" = 1 ] && grp=true
  if [ "$grp" = true ]; then why="undoing a full restart stops every node of the HA group and starts it again (the same stop as the full restart)"
  else why="undoing stops the new nodes and puts the existing nodes' settings back with a reload; the running nodes keep running"
  fi
  printf '{"supported":true,"requested":%s,"rollback_restarts_group":%s,"rollback_effect":%s,"not_undone":[{"code":"master_start_stalled","why":%s},{"code":"rollback_blocked","why":%s},{"code":"connection_gone","why":%s},{"code":"state_write_failed","why":%s},{"code":"changed_after_job","why":%s}]}' \
    "$([ "$AUTO_ROLLBACK" = 1 ] && echo true || echo false)" "$grp" "$(json_str "$why")" "$(json_str "$AR_STALLED_WHY")" "$(json_str "$AR_BLOCKED_WHY")" "$(json_str "$AR_GONE_WHY")" "$(json_str "$AR_STATE_WHY")" "$(json_str "$AR_CHANGED_WHY")"
}
# old_records_json: [{node, role, db, host, folder, folder_exists, copied_log_path, row}] of the plan: what an earlier
# node of a name being added left on each node (host: that name; row: an applied position to delete, its path)
old_records_json() {
  local e h role db x dir there rowp procs first=1
  printf '['
  for e in "${OLDREC[@]}"; do
    IFS=$'\x1f' read -r h role db x dir there rowp procs <<< "$e"
    [ $first = 1 ] || printf ','; first=0
    printf '{"node":%s,"role":%s,"db":%s,"host":%s,"folder":%s,"folder_exists":%s,"copied_log_path":%s,"row":%s,"replication_running":%s}' \
      "$(json_str "$h")" "$(json_str "$role")" "$(json_str "$db")" "$(json_str "$x")" "$(json_str "$dir")" \
      "$([ "$there" = 1 ] && echo true || echo false)" "$(json_str "$rowp")" "$([ -n "$rowp" ] && echo true || echo false)" \
      "$([ "$procs" != 0 ] && echo true || echo false)"
  done
  printf ']'
}
json_arr() { local first=1 x; printf '['; for x in "$@"; do [ $first = 1 ] || printf ','; first=0; json_str "$x"; done; printf ']'; }

diff_json() {   # diff_json "host<TAB>key<TAB>value<TAB>local value"... : [{"host","key","value","local_value"}]
  local r first=1 h k v lv
  printf '['
  for r in "$@"; do
    # split by hand: a tab IFS would merge the empty fields (a value that is not set)
    h=${r%%$'\t'*}; r=${r#*$'\t'}; k=${r%%$'\t'*}; r=${r#*$'\t'}; v=${r%%$'\t'*}; lv=${r#*$'\t'}
    [ $first = 1 ] || printf ','; first=0
    printf '{"host":%s,"key":%s,"value":%s,"local_value":%s}' "$(json_str "$h")" "$(json_str "$k")" "$(json_str "$v")" "$(json_str "$lv")"
  done
  printf ']'
}

# name_nodes_json / hosts_table_json: the name part of the plan (check_options shows the same)
name_nodes_json() {
  local first3=1 nh ni
  printf '['
  for nh in "$L" "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
    ni=${NODE_INFO[$nh]:-}
    [ $first3 = 1 ] || printf ','; first3=0
    printf '{"host":%s,"use_user_hosts":%s,"hosts_file":%s,"cub_master":%s,"ip":%s}' "$(json_str "$nh")" \
      "$(is_yes "$(kv "$ni" USE_USER_HOSTS)" && echo true || echo false)" "$([ "$(kv "$ni" HOSTS_FILE)" = yes ] && echo true || echo false)" \
      "$([ "$(kv "$ni" CUB_MASTER)" = yes ] && echo true || echo false)" "$([ -n "${GIVEN_IP[${nh,,}]:-}" ] && json_str "${GIVEN_IP[${nh,,}]}" || echo null)"
  done
  printf ']'
}
hosts_table_json() {
  local first3=1 hk bn hn hv
  printf '['
  for hk in "${H_NAMES[@]}"; do
    [ $first3 = 1 ] || printf ','; first3=0
    printf '{"name":%s,"ip":%s,"used_by":%s,"ip_by_node":{' "$(json_str "${H_DISP[$hk]}")" \
      "$([ -n "${H_IP[$hk]}" ] && json_str "${H_IP[$hk]}" || echo null)" "$(json_arr ${H_USED[$hk]})"
    bn=1
    for hv in ${H_BYNODE[$hk]}; do
      hn=${hv%%=*}
      [ $bn = 1 ] || printf ','; bn=0
      printf '%s:%s' "$(json_str "$hn")" "$(json_str "${hv#*=}")"
    done
    printf '},"consistent":%s,"problem":%s,"message":%s}' "${H_CONS[$hk]}" \
      "$([ -n "${H_PROB[$hk]}" ] && json_str "${H_PROB[$hk]}" || echo null)" "$(json_str "${H_MSG[$hk]}")"
  done
  printf ']'
}

write_plan() {
  local i h db first=1 tmp="$JOB_DIR/plan.tmp" final_n final_r k=${#D[@]}
  final_n=$(final_node_list); final_r=$(final_replica_list)
  {
    local lrole=$LOCAL_STATE
    [ "$lrole" = single ] && lrole=master
    printf '{"local":{"host":%s,"state":%s},"case":%s,"master_host":%s,"db_names":%s,' \
      "$(json_str "$L")" "$(json_str "$LOCAL_STATE")" "$CASE_NO" "$(json_str "$MASTER_HOST")" "$(json_arr "${D[@]}")"
    printf '"backup_source":{"host":%s,"state":%s},' "$(json_str "$L")" "$(json_str "$SRC_STATE")"
    printf '"nodes":['
    printf '{"host":%s,"role":%s,"new":false,"version":%s,"local":true}' "$(json_str "$L")" "$(json_str "$lrole")" "$(json_str "$VERSION")"
    for i in "${!EX_HOST[@]}"; do
      printf ',{"host":%s,"role":%s,"new":false,"version":%s,"local":false}' "$(json_str "${EX_HOST[$i]}")" \
        "$(json_str "${EX_ROLE[$i]}")" "$(json_str "$(kv "${NODE_INFO[${EX_HOST[$i]}]:-}" VERSION)")"
    done
    for i in "${!NEW_HOST[@]}"; do
      printf ',{"host":%s,"role":%s,"new":true,"version":%s,"local":false}' "$(json_str "${NEW_HOST[$i]}")" \
        "$(json_str "${NEW_ROLE[$i]}")" "$(json_str "$(kv "${NODE_INFO[${NEW_HOST[$i]}]:-}" VERSION)")"
    done
    printf '],'
    if [ "$LOCAL_STATE" = single ]; then
      printf '"convert":{"ha_databases":%s,"restart_databases":%s,"other_running_databases":%s,"single_databases":%s},' \
        "$(json_arr "${D[@]}")" "$(json_arr "${UP_BEFORE[@]}")" "$(json_arr "${OTHERS_UP[@]}")" "$(json_arr "${SINGLES[@]}")"
    else
      printf '"convert":null,'
    fi
    local conf=()
    if [ "$LOCAL_STATE" = single ]; then
      conf+=("confirm_master_restart")
      [ ${#OTHERS_UP[@]} -ge 1 ] && conf+=("confirm_other_db_restart")
    fi
    for h in "${NEW_HOST[@]}"; do [ -n "${N_OTHERS_UP[$h]// /}" ] && [ "$START_HA" = 1 ] && { conf+=("confirm_new_node_db_restart"); break; }; done
    [ "$FULL_RESTART" = 1 ] && conf+=("confirm_full_restart")
    [ ${#OLDREC[@]} -gt 0 ] && conf+=("confirm_old_records_removal")
    printf '"confirm_required":%s,' "$(json_arr "${conf[@]}")"
    printf '"old_records":%s,"dba_password_needed":%s,' "$(old_records_json)" "$(json_arr "${OLDREC_DBS[@]}")"
    printf '"new_node_databases":['
    first=1
    for h in "${NEW_HOST[@]}"; do
      [ $first = 1 ] || printf ','; first=0
      printf '{"host":%s,"running":%s,"staying_single":%s}' "$(json_str "$h")" "$(json_arr ${N_OTHERS_UP[$h]})" "$(json_arr ${N_OTHERS_REG[$h]})"
    done
    printf '],"node_paths":['
    first=1
    for h in "${NEW_HOST[@]}"; do
      for db in "${D[@]}"; do
        [ $first = 1 ] || printf ','; first=0
        printf '{"host":%s,"db":%s,"vol":%s,"log":%s,"lob":%s,"repl_log_home":%s,"receive":%s}' "$(json_str "$h")" "$(json_str "$db")" \
          "$(json_str "${NV[$h/$db]}")" "$(json_str "${NLG[$h/$db]}")" "$(json_str "${NLOB[$h/$db]}")" "$(json_str "${N_HOME[$h]}")" "$(json_str "$(rbk_root "$h")")"
      done
    done
    printf '],'

    printf '"changes":['
    first=1
    for h in "$L" "${EX_HOST[@]}"; do
      [ $first = 1 ] || printf ','; first=0
      printf '{"host":%s,"file":"cubrid_ha.conf","key":"ha_node_list","before":%s,"after":%s}' "$(json_str "$h")" "$(json_str "$NODE_LIST")" "$(json_str "$final_n")"
      printf ',{"host":%s,"file":"cubrid_ha.conf","key":"ha_replica_list","before":%s,"after":%s}' "$(json_str "$h")" "$(json_str "$REPLICA_LIST")" "$(json_str "$final_r")"
    done
    for h in "${NEW_HOST[@]}"; do
      printf ',{"host":%s,"file":"cubrid_ha.conf","key":"ha_node_list","before":"","after":%s}' "$(json_str "$h")" "$(json_str "$final_n")"
    done
    printf '],"primary_key_check":['
    first=1
    for db in "${D[@]}"; do
      [ $first = 1 ] || printf ','; first=0
      printf '{"db":%s,"status":%s,"tables":%s,"message":%s}' "$(json_str "$db")" "$(json_str "${PK_STATUS[$db]:-not_logged_in}")" \
        "$(json_arr ${PK_TABLES[$db]:-})" "$(json_str "${PK_MSG[$db]:-}")"
    done
    printf '],"backup_bytes":%s,"transfer_bytes":%s,' "${JOB[backup_bytes]:-0}" "$(( ${JOB[backup_bytes]:-0} * ${#NEW_HOST[@]} ))"
    # upper bounds: the volume folder size (a backup holds only the used pages, often far less) and its transfer to
    # all new nodes (one after the other) at the limit; null without a limit
    local rate=$(( TRANSFER_MB * 1048576 )) secs
    printf '"transfer_limit_mb_per_sec":%s,"databases":[' "$TRANSFER_MB"
    first=1
    for db in "${D[@]}"; do
      [ $first = 1 ] || printf ','; first=0
      secs=null; [ $rate -gt 0 ] && secs=$(( (${DB_BYTES[$db]:-0} * ${#NEW_HOST[@]} + rate - 1) / rate ))
      local est=null estsecs=null
      if [ -n "${DB_EST[$db]:-}" ]; then
        est=${DB_EST[$db]}; [ $rate -gt 0 ] && estsecs=$(( (est * ${#NEW_HOST[@]} + rate - 1) / rate ))
      fi
      printf '{"db":%s,"backup_bytes_max":%s,"transfer_seconds_max":%s,"backup_bytes_est":%s,"transfer_seconds_est":%s}' \
        "$(json_str "$db")" "${DB_BYTES[$db]:-0}" "$secs" "$est" "$estsecs"
    done
    secs=null; [ $rate -gt 0 ] && secs=$(( (${JOB[backup_bytes]:-0} * ${#NEW_HOST[@]} + rate - 1) / rate ))
    printf '],"transfer_seconds_max":%s,' "$secs"
    local nn
    nn=$(list_hosts "$final_n" | wc -w)
    printf '"process_increase":['
    first=1
    for h in "$L" "${EX_HOST[@]}"; do
      [ $first = 1 ] || printf ','; first=0
      printf '{"host":%s,"copylogdb":%s,"applylogdb":%s}' "$(json_str "$h")" "$(( ${#NEW_SLAVES[@]} * k ))" "$(( ${#NEW_SLAVES[@]} * k ))"
    done
    for i in "${!NEW_HOST[@]}"; do
      local c=$(( (nn - 1) * k ))
      [ "${NEW_ROLE[$i]}" = replica ] && c=$(( nn * k ))
      printf ',{"host":%s,"copylogdb":%s,"applylogdb":%s}' "$(json_str "${NEW_HOST[$i]}")" "$c" "$c"
    done
    printf '],"env_diffs":%s,"ha_param_diffs":%s,"env_mismatch":%s' "$(diff_json "${ENV_DIFF[@]}")" "$(diff_json "${HA_DIFF[@]}")" \
      "$(diff_json "${ENV_MISMATCH[@]}")"
    printf ',"archive_check":{"master":%s,"databases":[' "$(json_str "$MASTER_HOST")"
    local r f8 first2=1
    for r in "${ARV_CHECK[@]}"; do
      f8=(); while :; do f8+=("${r%%$'\t'*}"); [[ $r == *$'\t'* ]] || break; r=${r#*$'\t'}; done
      [ $first2 = 1 ] || printf ','; first2=0
      printf '{"db":%s,"force_remove_log_archives":%s,"log_max_archives":%s,"archives":%s,"archives_per_hour":%s,"window_seconds":%s,"status":%s,"message":%s}' \
        "$(json_str "${f8[0]}")" "$(json_str "${f8[1]}")" "${f8[2]}" "${f8[3]}" "$([ "${f8[4]}" = - ] && echo null || echo "${f8[4]}")" "${f8[5]}" "$(json_str "${f8[6]}")" "$(json_str "${f8[7]}")"
    done
    printf ']}'
    printf ',"name_resolution":%s,"name_resolution_used":%s,"name_nodes":%s,"hosts_table":%s' "$(json_str "$NAME_RES")" \
      "$(json_str "$NAME_USED")" "$(name_nodes_json)" "$(hosts_table_json)"
    printf ',"restart_pending":['
    local first3=1 hv hn
    for hv in "${RP_PLAN[@]}"; do
      # the full restart restarts the existing nodes (cub_master and broker)
      [ "$FULL_RESTART" = 1 ] && fr_existing "${hv%%$'\t'*}" && continue
      [ $first3 = 1 ] || printf ','; first3=0
      hn=${hv#*$'\t'}
      printf '{"host":%s,"reasons":%s}' "$(json_str "${hv%%$'\t'*}")" "$(json_arr ${hn//,/ })"
    done
    printf ']'
    # full restart: needed when an existing node's cub_master would keep the old names
    printf ',"full_restart":{"needed":%s,"chosen":%s,"reasons":[' "$([ "$FR_NEED" = 1 ] && echo true || echo false)" \
      "$([ "$FULL_RESTART" = 1 ] && echo true || echo false)"
    first3=1
    for hv in "${FR_REASONS[@]}"; do
      [ $first3 = 1 ] || printf ','; first3=0
      hn=${hv#*$'\t'}
      printf '{"host":%s,"reasons":%s}' "$(json_str "${hv%%$'\t'*}")" "$(json_arr ${hn//,/ })"
    done
    local so=() sa=() x
    if [ "$FR_NEED" = 1 ]; then
      read -ra so <<< "$(fr_stop_order)"
      sa=("$MASTER_HOST" "${NEW_HOST[@]}")
      for x in $(existing_order); do [ "$x" = "$MASTER_HOST" ] || sa+=("$x"); done
    fi
    # the rollback of a full restart stops the group again (in stop_order) and starts it from the old master
    printf '],"stop_order":%s,"start_order":%s,"rollback_restarts_group":%s,"nodes":[' "$(json_arr "${so[@]}")" "$(json_arr "${sa[@]}")" \
      "$([ "$FR_NEED" = 1 ] && echo true || echo false)"
    first3=1
    if [ "$FR_NEED" = 1 ]; then
      for x in $(existing_order); do
        [ $first3 = 1 ] || printf ','; first3=0
        printf '{"host":%s,"broker":%s,"manager":%s,"gateway":%s,"other_databases":%s}' "$(json_str "$x")" \
          "$([ "${FR_BROKER[$x]}" = 1 ] && echo true || echo false)" "$([ "${FR_MANAGER[$x]}" = 1 ] && echo true || echo false)" \
          "$([ "${FR_GATEWAY[$x]}" = 1 ] && echo true || echo false)" \
          "$(json_arr ${FR_OTHERS[$x]})"
      done
    fi
    printf ']}'
    # cubrid.conf [service] service= of every node; "after" for the nodes the job sets up (heartbeat unless --no-service-heartbeat)
    printf ',"service_heartbeat":{"setting":%s,"nodes":[' "$(json_str "$SERVICE_HB")"
    first3=1
    for x in "$L" "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
      [ $first3 = 1 ] || printf ','; first3=0
      local cur after
      cur=$(kv "${NODE_INFO[$x]:-}" SERVICE); after=$cur
      if [[ " ${NEW_HOST[*]} " == *" $x "* ]] || { [ "$x" = "$L" ] && [ "$LOCAL_STATE" = single ]; }; then
        after=$(service_after "$x"); after=${after:-$cur}
      fi
      printf '{"host":%s,"service":%s,"after":%s}' "$(json_str "$x")" "$(json_str "$cur")" "$(json_str "$after")"
    done
    printf ']}'
    printf ',"warnings":%s,"warning_items":%s,"auto_rollback":%s,"steps":[' "$(json_arr "${WARN[@]}")" "$(warn_items_json)" "$(auto_rollback_json)"
    for i in "${!S_ID[@]}"; do
      [ "$i" = 0 ] || printf ','
      printf '{"no":%s,"stage":%s,"id":%s,"title":%s,"node":%s,"db":%s,"actor":"script"}' "$((i + 1))" "$(json_str "${S_STAGE[$i]}")" \
        "$(json_str "${S_ID[$i]}")" "$(json_str "${S_TITLE[$i]}")" "$(json_str "${S_NODE[$i]}")" "$(json_str "${S_DB[$i]}")"
    done
    printf ']}\n'
  } > "$tmp"
  mv -f "$tmp" "$JOB_DIR/plan"
}

# ------------------------------------------------ main

close_masters() {   # the job's ssh connections, one per node (the watcher closes them too; this covers a lost watcher)
  [ -f "$SSH_CONFIG" ] || return 0
  local h
  for h in $(awk '$1 == "Host" { for (i = 2; i <= NF; i++) if ($i !~ /[*?!]/) print $i }' "$SSH_CONFIG"); do
    timeout 10 ssh -F "$SSH_CONFIG" -O exit "$h" </dev/null >/dev/null 2>&1
  done
}

# undo_pending: the undo log has a change not undone yet
undo_pending() { [ -s "$UNDO" ] && awk -F'\t' '$1 == "U" { u[$2] = 1; n++ } $1 == "D" && ($2 in u) { delete u[$2]; n-- } END { exit !(n > 0) }' "$UNDO"; }
# group_down: a full restart stopped the group and the old master was not seen active since, or a rollback's
# group_start stopped it (rb_down_at) and it did not become active again
group_down() { { [ -n "${JOB[full_down_at]:-}" ] && [ -z "${JOB[full_downtime_sec]:-}" ]; } || [ -n "${JOB[rb_down_at]:-}" ]; }
# group_down_note: "The HA group is stopped (since <when the old master stopped>)"; once the old master's HA start was
# sent (master_start_at), it may run there: "..., except <old master>, whose HA start was sent at <when> ..."
group_down_note() {
  local since=${JOB[full_down_at]:-} ms=${JOB[master_start_at]:-}
  [ -n "${JOB[full_downtime_sec]:-}" ] && since=${JOB[rb_down_at]:-$since}
  fmt_at() { date -d "@$1" '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo "$1"; }
  if [ -n "$ms" ]; then
    printf 'The HA group is stopped (since %s), except possibly %s (the old master): its cubrid heartbeat start was sent at %s, so HA may run or be starting there' "$(fmt_at "$since")" "${MASTER_HOST:-the old master}" "$(fmt_at "$ms")"
  else
    printf 'The HA group is stopped (since %s)' "$(fmt_at "$since")"
  fi
}
# undo_note <why>: a job that stopped with the HA group stopped or with changes not undone: said first in what to do
undo_note() {
  local a
  if group_down; then
    JOB[group_down]=yes
    a=$(group_down_note)
    # the undo that starts the group (group_start) belongs to the old master: left out with it
    local gs
    gs=$(awk -F'\t' '$1 == "U" && $5 == "group_start" { print $4; exit }' "$UNDO" 2>/dev/null); gs=${gs:-$MASTER_HOST}
    if [ -n "$gs" ] && is_abandoned "$gs"; then
      a+=" and the old master $gs was left out of the rollback, so the rollback does not start the group: start HA by hand, first on the node with the newest data (cubrid heartbeat start), then on the others"
    else
      a+=": roll this job back (action rollback) to start it again from the old master"
    fi
  else
    a="Roll this job back (action rollback): $1"
  fi
  JOB[error_action]="$a${JOB[error_action]:+. }${JOB[error_action]:-}"
}

# rb_incomplete: rollback_incomplete with the node, the undo that failed (or the HA check) and what to do
# rb_cancelled [auto]: the rollback stopped on a cancel (rollback_all 3); a rollback by request takes the error, the
# automatic one keeps the run's own and says it in the message
rb_cancelled() {
  local m="the rollback was cancelled before ${RB_STOP_STEP:-its next undo}${RB_STOP_NODE:+ on $RB_STOP_NODE}; not undone: ${JOB[rollback_remaining]:-nothing}"
  [ -n "${JOB[rollback_left_starting]:-}" ] && m+="; a start that was ended there left running: ${JOB[rollback_left_starting]}"
  # an undo that failed before the cancel stays in the report (rollback_failed_*)
  if [ -n "$RB_FAILS" ]; then
    m+="; could not undo: $RB_FAILS"
    JOB[rollback_failed_node]=$RB_FAIL_NODE JOB[rollback_failed_command]=$(one_line "$RB_FAIL_CMD" | cut -c1-200) JOB[rollback_failed_output]=$RB_FAIL_OUT
  fi
  if [ "${1:-}" = auto ]; then JOB[message]="${JOB[message]:+${JOB[message]}; }$m"
  else JOB[error]=rollback_cancelled JOB[message]=$m
  fi
  JOB[error_action]=$(action_for rollback_cancelled)
  [ -n "${JOB[rollback_left_starting]:-}" ] && JOB[error_action]+=". Processes a cancelled start left running (rollback_left_starting) may still boot there: the next rollback goes on with them (it stops what it has to stop first)"
}
rb_incomplete() {
  JOB[error]=rollback_incomplete
  JOB[rollback_failed_node]=$RB_FAIL_NODE JOB[rollback_failed_command]=$(one_line "$RB_FAIL_CMD" | cut -c1-200)
  JOB[rollback_failed_output]=$RB_FAIL_OUT
  if [ -n "$RB_FAILS" ]; then
    JOB[error_action]="Undoing ${JOB[rollback_failed_command]} failed on $RB_FAIL_NODE (${RB_FAIL_OUT:-no output}): fix the cause on that node (cubrid heartbeat status, the logs in \$CUBRID/log), then roll this job back again; what was undone is skipped and the rest (unrestored) is tried again"
  elif [ -n "$RB_HA_NODES" ]; then
    JOB[error_action]="Every change was undone, but HA does not run on $RB_HA_NODES: check there why (cubrid heartbeat status, the logs in \$CUBRID/log) and start it with cubrid heartbeat start in a shell there, then roll this job back again (it only checks HA again)"
  else
    JOB[error_action]=$(action_for rollback_incomplete)
  fi
}

# rb_result: after every undo was done and the HA check passed: rolled_back, or rolled_back_with_warnings with
# rollback_warnings (HA not checked or not running on a node the job did not stop); RB_ACTION what to do
rb_result() {
  local a=""
  JOB[rollback_result]=rolled_back JOB[rollback_warnings]=""
  if [ -n "$RB_HA_WARN" ]; then
    JOB[rollback_result]=rolled_back_with_warnings JOB[rollback_warnings]=$RB_HA_WARN
    log "rolled back with warnings: $RB_HA_WARN"
    [ -n "$RB_HA_WARN_NODES" ] && a="Every change was undone. HA does not run on $RB_HA_WARN_NODES, which this job did not stop or restart: check there why (cubrid heartbeat status, the logs in \$CUBRID/log) and start it with cubrid heartbeat start"
    [ -n "$RB_HA_WARN_TOUCHED" ] && a="${a:-Every change was undone.}${a:+.} HA does not run on $RB_HA_WARN_TOUCHED, where it did not fully run when the job started and the job stopped or restarted it: check there whether it should run (cubrid heartbeat status, the logs in \$CUBRID/log) and start it with cubrid heartbeat start if so"
  fi
  # what an earlier node of the same name left and this job removed: not put back (it only stopped replication of a
  # node of that name); the rows as they were are in the job folder
  if [ -n "${JOB[old_records_result]:-}" ]; then
    JOB[old_records_restored]=no
    a="${a:-Every change was undone.}${a:+.} The earlier node's log copy folders and applied positions that this job removed are not put back (they would only stop replication of a node of that name; the rows as they were are in old_records_removed in the job folder)"
  fi
  RB_ACTION=$a
  return 0
}

# rb_not_started <status>: a rollback that failed before it undid anything (a check failed)
# leaves the job as it was: its file comes back with the reason added; the lock goes as at every end
rb_not_started() {
  local code=${JOB[error]:-$1} msg=${JOB[message]:-} act kvl k
  act=$(action_for "$code")
  [ -n "${JOB[error_action]:-}" ] && act=${JOB[error_action]}
  local cf=${JOB[changed_files]:-}
  JOB=()
  while IFS= read -r kvl; do [ -n "$kvl" ] && JOB[${kvl%%=*}]=${kvl#*=}; done < "$JOB_DIR/job.before_rollback"
  JOB[changed_files]=$cf JOB[changed_kept]=""
  unset 'JOB[rollback_requested_at]'   # row 325: this rollback did write
  # the job's own message and action, kept once: a second rollback that does not start replaces the first one's reason
  [ -n "${JOB[rollback_not_started]:-}" ] || { JOB[message_before_rollback]=${JOB[message]:-}; JOB[action_before_rollback]=${JOB[error_action]:-}; }
  JOB[rollback_not_started]=$code JOB[rollback_not_started_message]=$msg
  JOB[message]="${JOB[message_before_rollback]:+${JOB[message_before_rollback]}; }the rollback did not start ($code: $msg)"
  JOB[error_action]="The rollback did not start: $act${JOB[action_before_rollback]:+. Then, as before: ${JOB[action_before_rollback]}}"
  # no room for the new file: the job's own file comes back as it was (a rename needs no room), not the rollback's
  job_write || { mv -f "$JOB_DIR/job.before_rollback" "$JOB_DIR/job" 2>/dev/null; status_json_write "$JOB_DIR"; }
  rm -f "$JOB_DIR/job.before_rollback"
  [ -s "$JOB_DIR/inflight.before_rollback" ] && mv -f "$JOB_DIR/inflight.before_rollback" "$JOB_DIR/inflight"
  lock_edit lock_free_fn
  close_masters
  log "the rollback did not start ($code: $msg): the job is left as it was"
  rm -f "$RESERVE"
  exit 0
}

# cl_not_started: a cleanup refused before it removed anything: the job is put back as it was, with the reason in
# cleanup_not_started and cleanup_not_started_message (its own status, message and kept stay)
cl_not_started() {
  local code=${JOB[error]:-$1} msg=${JOB[message]:-} kvl
  JOB=()
  while IFS= read -r kvl; do [ -n "$kvl" ] && JOB[${kvl%%=*}]=${kvl#*=}; done < "$JOB_DIR/job.before_cleanup"
  JOB[cleanup_not_started]=$code JOB[cleanup_not_started_message]=$msg
  job_write || { mv -f "$JOB_DIR/job.before_cleanup" "$JOB_DIR/job" 2>/dev/null; status_json_write "$JOB_DIR"; }
  rm -f "$JOB_DIR/job.before_cleanup"
  lock_edit lock_free_fn
  close_masters
  log "the cleanup did not start ($code: $msg): the job is left as it was"
  rm -f "$RESERVE"
  exit 0
}

# blocked_action <node> <command> <reason> [again]: what to do when a command may still run on a node
# (rollback_blocked); "again" only when something of the job was undone already (undone partly)
blocked_action() {
  local ag=${4:+ again}
  case $3 in
    connection_gone) echo "The connection to $1 is gone (the job cannot log in again): check the network and the node, then roll this job back with the passwords" ;;
    still_running) echo "A command still runs on $1 ($2): wait until it ends there (ps -ef on that node), then roll this job back$ag" ;;
    check_failed) echo "Whether a command still runs on $1 could not be checked ($2): look on that node (ps -ef), then roll this job back$ag" ;;
    *) echo "No answer from $1: a command may still run there ($2): wait until it ends there (ps -ef on that node), then roll this job back$ag" ;;
  esac
}

# rb_ever_undone: something of the job was undone (by this rollback, or an earlier one: its done lines in the undo log)
rb_ever_undone() { [ "${RB_DONE_N:-0}" != 0 ] || grep -q "^D"$'\t' "$UNDO" 2>/dev/null; }

# rb_begin: before the first undo a rollback sends; until then a failure leaves the job as it was (rb_not_started)
rb_begin() {
  [ "$ACTION" = rollback ] && [ "${RB_BEGUN:-0}" = 0 ] || return 0
  RB_BEGUN=1; rm -f "$JOB_DIR/job.before_rollback" "$JOB_DIR/inflight.before_rollback" "$JOB_DIR/steps.before_rollback"
}

finish() {   # finish <status>
  rm -f "$RESERVE"   # its room is for the end's state
  # a rollback that undid nothing leaves the job as it was
  [ "$ACTION" = rollback ] && [ "${RB_BEGUN:-0}" = 0 ] && [ -s "$JOB_DIR/job.before_rollback" ] && rb_not_started "$1"
  # so does a cleanup that removed nothing (refused before its removals)
  [ "$ACTION" = cleanup ] && [ "${CL_BEGUN:-0}" = 0 ] && [ -s "$JOB_DIR/job.before_cleanup" ] && cl_not_started "$1"
  # a job that stopped without undoing what it changed (or with the group stopped): the rollback is said first
  case $1 in fail|cancelled)
    if [ "$ACTION" = run ] && { group_down || { [ "${JOB[undone]:-}" != yes ] && undo_pending; }; }; then
      undo_note "changes were made and not undone"
    # nothing to undo: the general advice (roll back) is replaced
    elif [ "$ACTION" = run ] && [ "${JOB[error_action]:-}" = "$(action_for "${JOB[error]:-}")" ]; then
      case ${JOB[error]:-} in
        cancelled) JOB[error_action]="Cancelled before anything was changed: there is nothing to roll back" ;;
        state_write_failed) JOB[error_action]="Free room on the disk of \$CUBRID/tmp/ha_add_nodes on this server (or make it writable again), then run again (nothing was changed)" ;;
      esac
    fi ;;
  rollback_failed)
    { [ -n "${JOB[unrestored]:-}" ] || group_down || [ "${JOB[error]:-}" = rollback_incomplete ]; } && undo_note "the rollback did not finish" ;;
  rollback_cancelled)
    undo_note "the rollback was cancelled" ;;
  esac
  if [ "$1" = rollback_blocked ]; then
    # what blocks: the command that may still run, and where (an undo that did not answer, or the job's own last one)
    local bn=${RB_BLOCK_NODE:-${LAST_ACTION%% *}} bc=${RB_BLOCK_CMD:-$(last_cmd)}
    JOB[blocked_node]=$bn JOB[blocked_command]=$(one_line "$bc" | cut -c1-200) JOB[blocked_reason]=${RB_BLOCK_REASON:-no_answer}
    local ag=again; [ "${JOB[undone]:-}" = no ] && ag=""
    JOB[error_action]=$(blocked_action "$bn" "${JOB[blocked_command]}" "${JOB[blocked_reason]}" "$ag")
    # the job folder full as well: both said (with a gone connection the rollback needs the passwords again)
    if [ "${RB_JD_FULL:-0}" = 1 ]; then
      if [ "${JOB[blocked_reason]}" = connection_gone ]; then
        JOB[error_action]="The job's folder on this server cannot be written (the disk of \$CUBRID/tmp/ha_add_nodes is full or read-only), so the rollback stopped while ${JOB[blocked_command]} on $bn was not followed (it may still run there), and the connection to $bn is gone (the job cannot log in again): free room on that disk (or make it writable again), check the network and the node, then roll this job back with the passwords"
      else
        JOB[error_action]="The job's folder on this server cannot be written (the disk of \$CUBRID/tmp/ha_add_nodes is full or read-only), so the rollback stopped while ${JOB[blocked_command]} on $bn was not followed (it may still run there): free room on that disk (or make it writable again), then roll this job back${ag:+ again}"
      fi
    fi
    # blocked with the HA group stopped (the run's full restart, or this rollback's group_start): said first
    if group_down; then JOB[group_down]=yes; JOB[error_action]="$(group_down_note). ${JOB[error_action]}"; fi
  fi
  # a rollback without abandoned nodes: what was left there, and what to do before such a machine starts again
  if [ ${#ABANDON[@]} -gt 0 ]; then
    JOB[error_action]="${JOB[error_action]:+${JOB[error_action]}. }What this job changed on ${ABANDON[*]} was not undone (listed in abandoned). If such a machine comes back, cubrid service start there starts HA with the job's settings (heartbeat in service= of [service] in cubrid.conf): before it starts again, remove heartbeat from service= there (or run cubrid heartbeat stop there at once), then put back the listed files by hand"
  fi
  # the lock goes at every end, first, the final state last. The end is decided before (ending): killed in between, the
  # job is seen with that end (the watch, the manager), not as interrupted
  # no room for a new file: the line is added to the one there (a few bytes, usually in its last block), so the job
  # is not taken as killed (interrupted) after it ended
  JOB[ending]=$1; job_write || { printf 'ending=%s\n' "$1" >> "$JOB_DIR/job"; } 2>/dev/null || log "the end ($1) could not be written to the job file"
  lock_edit lock_free_fn
  JOB[status]=$1; JOB[phase]=done; JOB[ended_at]=$(epoch); JOB[detail]=""
  job_write
  close_masters
  log "job ends: $1"
  exit 0
}

# rollback and cleanup work on an earlier job's folder: keep what describes that job
if [ "$ACTION" = rollback ] || [ "$ACTION" = cleanup ]; then
  while IFS= read -r kvl; do
    case ${kvl%%=*} in case|db_names|kept|downtime_sec|lost_nodes|lost_actions|full_down_at|full_downtime_sec|rb_down_at|master_start_at|auto_rollback|auto_rollback_result|auto_rollback_note|undone|old_records|old_records_tables|old_records_result|run_warnings) JOB[${kvl%%=*}]=${kvl#*=} ;;
      status) PREV_STATUS=${kvl#*=} ;; esac
  done < <(cat "$JOB_DIR/job" 2>/dev/null)
  # the job as it was: put back if the rollback fails before it undoes anything (rb_not_started)
  # (and the command a killed job had in flight: every call on a node rewrites that file)
  if [ "$ACTION" = rollback ]; then
    cp -f "$JOB_DIR/job" "$JOB_DIR/job.before_rollback" 2>/dev/null || rm -f "$JOB_DIR/job.before_rollback"
    rm -f "$JOB_DIR/inflight.before_rollback"; [ -s "$JOB_DIR/inflight" ] && cp -f "$JOB_DIR/inflight" "$JOB_DIR/inflight.before_rollback"
  fi
fi
RB_BEGUN=0 CL_BEGUN=0
JOB[uuid]=$UUID; JOB[action]=$ACTION; JOB[status]=running; JOB[phase]=$([ "$ACTION" = rollback ] && echo rollback || echo run); JOB[started_at]=$(epoch); JOB[pid]=$$
JOB[pid_start]=$(proc_start $$)
JOB[task]=ha_task JOB[job]=$JOB_KIND
if [ "$ACTION" = plan ] || [ "$ACTION" = run ]; then JOB[auto_rollback]=$([ "$AUTO_ROLLBACK" = 1 ] && echo yes || echo no); fi
# the step table first, so the first state the manager sees already has a running step
if [ "$ACTION" != rollback ] && [ "$ACTION" != cleanup ]; then
  S_ID=(precheck) S_TITLE=("Check this server") S_NODE=("") S_DB=("") S_STATE=(running) S_DETAIL=("") S_STAGE=(S1)
  steps_write
fi
# a cleanup writes its first state once it holds the lock: refused (busy), the earlier job's file stays as it was and
# the manager answers busy
[ "$ACTION" = cleanup ] || job_write
log "$PROG $ACTION (job $UUID)"
if ! lock_edit lock_take_fn; then
  JOB[error]=busy; JOB[message]="another job runs on this server: $LOCKED"; JOB[error_action]=$(action_for busy)
  [ "$ACTION" = rollback ] && finish fail
  if [ "$ACTION" = cleanup ]; then
    log "the cleanup did not start: ${JOB[message]}"
    rm -f "$RESERVE"
    exit 1
  fi
  job_write
  JOB[status]=fail; JOB[phase]=done; job_write
  rm -f "$RESERVE"
  exit 1
fi
# the job as it was, once the lock is held (another cleanup of the same job, refused busy, leaves this file alone): put
# back if the cleanup is refused before it removes anything (cl_not_started)
[ "$ACTION" = cleanup ] && { cp -f "$JOB_DIR/job" "$JOB_DIR/job.before_cleanup" 2>/dev/null || rm -f "$JOB_DIR/job.before_cleanup"; }
# the arguments and descriptor 5 (refused here, with the lock held: a rollback or cleanup leaves the job as it was)
[ -z "$USAGE_ERR" ] || { JOB[error]=invalid_request; JOB[message]="$USAGE_ERR"; finish fail; }
[ -z "$FD5_BAD" ] || { JOB[error]=invalid_request; JOB[message]="$FD5_BAD"; finish fail; }
# A9: the job folder's disk has at least 64 MB free at the start (the state files, the nodes' answers, the logs); less:
# nothing is done (a rollback or cleanup leaves the job as it was)
_kb=$(df -Pk "$JOB_DIR" 2>/dev/null | awk 'NR == 2 { print $4 }')
if [[ $_kb =~ ^[0-9]+$ ]] && [ "$_kb" -lt 65536 ]; then
  JOB[error]=job_dir_no_room JOB[message]="the disk of $JOB_DIR has $(( _kb / 1024 )) MB free, less than 64 MB"
  JOB[error_action]=$(action_for job_dir_no_room); finish fail
fi
# A5: only a successful job kept old databases aside; checked before anything is read (the job stays as it was)
if [ "$ACTION" = cleanup ] && [ "${PREV_STATUS:-}" != success ]; then
  JOB[error]=not_success_job JOB[message]="only a successful job's kept databases can be removed" JOB[error_action]=$(action_for not_success_job); finish fail
fi
[ "$ACTION" = cleanup ] && job_write
# check_server reads this server only: no login. A rollback without one may only reach this server (every other node
# abandoned: checked below when the job's nodes are known)
if { [ -n "$SSH_CONFIG" ] && [ ! -f "$SSH_CONFIG" ]; } || { [ -z "$SSH_CONFIG" ] && [ "$ACTION" != check_server ] && [ "$ACTION" != rollback ]; }; then
  JOB[error]=no_ssh_config; JOB[message]="no --ssh-config (the manager logs in to the nodes first)"; finish fail
fi
[ -f "$NODE_SCRIPT_L" ] || { JOB[error]=node_script_missing; JOB[message]="$NODE_SCRIPT_L is missing"; finish fail; }
# every action runs the node scripts, so every action checks them first (node_login_check)
if [ -z "$NODE_SHA" ]; then
  JOB[error]=no_reference_hash; JOB[message]="no --node-script-sha256: the nodes' scripts cannot be checked"; finish fail
fi

if ! parse_inputs; then JOB[error]=$FAIL_CODE; JOB[message]=$FAIL_MSG; finish fail; fi
# every node the job reaches has its login (a Host block of the manager's ssh settings): else no_ssh_config with the
# node, not a lost connection later (cleanup: a kept folder's node without one keeps its folder, not_removed)
case $ACTION in check_server|cleanup) ;; *)
  if [ -n "$SSH_CONFIG" ]; then
    _hosts=" $(awk '$1 == "Host" { for (i = 2; i <= NF; i++) if ($i !~ /[*?!]/) printf "%s ", $i }' "$SSH_CONFIG" 2>/dev/null) "
    for h in "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
      [ "$h" = "$L" ] || is_abandoned "$h" || [[ $_hosts == *" $h "* ]] && continue
      JOB[error]=no_ssh_config JOB[message]="no login for $h (the manager logs in to every node of the job first)"
      JOB[error_action]=$(action_for no_ssh_config); finish fail
    done
  fi ;;
esac

# rb_cl_version: this server's CUBRID version for node_login_check (plan and run read it in st_precheck)
rb_cl_version() {
  on_node "$L" 60 0 info || { fail precheck_failed "cannot read this server: $OUT"; return 1; }
  VERSION=$(kv "$OUT" VERSION)
  [ -n "$VERSION" ] || { fail precheck_failed "cannot read the CUBRID version here"; return 1; }
}

if [ "$ACTION" = rollback ]; then
  # the step list is not needed: the undo log has everything, done lines are skipped
  # the promotion is undone only with the job's --rollback-convert (the undo log marks where it ended)
  # the step table of the job being undone, so the screen sees rolled_back / rollback_failed per step
  if [ -s "$JOB_DIR/steps" ]; then
    S_ID=() S_TITLE=() S_NODE=() S_DB=() S_STATE=() S_DETAIL=() S_STAGE=()
    line="" f=()
    while IFS= read -r line; do
      # split by hand: read with a tab IFS would merge empty fields
      f=(); while :; do f+=("${line%%$'\t'*}"); [[ $line == *$'\t'* ]] || break; line=${line#*$'\t'}; done
      S_ID+=("${f[1]}"); S_TITLE+=("${f[2]}"); S_NODE+=("${f[3]}"); S_DB+=("${f[4]}"); S_STATE+=("${f[5]}"); S_DETAIL+=("${f[6]}"); S_STAGE+=("${f[7]:-}")
      # the step the job was in when it stopped
      [ "${f[5]}" = running ] && { S_STATE[${#S_STATE[@]}-1]=failed; S_DETAIL[${#S_DETAIL[@]}-1]="interrupted"; }
      # an earlier rollback's marks are set again by this one
      [ "${f[5]}" = rollback_failed ] || [ "${f[5]}" = rollback_not_tried ] && { S_STATE[${#S_STATE[@]}-1]=done; S_DETAIL[${#S_DETAIL[@]}-1]=""; }
    done < "$JOB_DIR/steps"
  fi
  for h in "${EX_HOST[@]}" "${NEW_HOST[@]}"; do NODE_LOCAL[$h]=0; done
  NODE_LOCAL[$L]=1
  if [ -z "$SSH_CONFIG" ]; then
    for h in "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
      [ "$h" = "$L" ] || is_abandoned "$h" && continue
      JOB[error]=no_ssh_config JOB[message]="no --ssh-config, and $h is not abandoned (the manager logs in to the nodes first)"; finish fail
    done
  fi
  # the node scripts are checked before any of them runs (as plan and run do in their node checks); a failure leaves
  # the job as it was (rb_not_started). Abandoned nodes are not reached
  if ! rb_cl_version; then JOB[error]=$FAIL_CODE JOB[message]=$FAIL_MSG JOB[error_action]=$(action_for "$FAIL_CODE"); finish fail; fi
  for h in "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
    is_abandoned "$h" && continue
    node_login_check "$h" || { JOB[error]=$FAIL_CODE JOB[message]=$FAIL_MSG JOB[error_action]=$(action_for "$FAIL_CODE"); finish fail; }
  done
  # the job's databases (the undo forms and the HA check after the rollback look at them)
  [ ${#D[@]} -gt 0 ] || read -ra D <<< "${JOB[db_names]:-}"
  # a job that was killed (interrupted): the command it had in flight may still run there. Like a lost connection,
  # that node is checked (busy) before its first undo, and the rollback is blocked while the command runs
  if [ "${PREV_STATUS:-}" = interrupted ] || [ "${PREV_STATUS:-}" = running ]; then
    if [ -s "$JOB_DIR/inflight.before_rollback" ]; then
      read -r ih ia irest < "$JOB_DIR/inflight.before_rollback"
      if [ -n "${ih:-}" ] && ! is_abandoned "$ih" && may_still_run "$ia"; then
        lost_add "$ih" "$ih $ia${irest:+ $irest}"
        log "the job was interrupted while $ih ran $ia: checked there before its undo"
      fi
      rm -f "$JOB_DIR/inflight"
    fi
  fi
  if [ ${#ABANDON[@]} -gt 0 ]; then
    # A6: an abandoned node is a node of the job, and does not answer this server: its ssh port (of the job) and the
    # manager's port (the nodes are taken to use the same one) are tried once, 3 s each, at its address (--node-ip,
    # else its name); a refused connection also means the machine is up. A name not found here cannot be tried:
    # refused unless the user confirmed abandoning it unchecked
    for x in "${ABANDON[@]}"; do
      ap="" addr=$x
      for i in "${!NEW_HOST[@]}"; do [ "${NEW_HOST[$i]}" = "$x" ] && ap=${NEW_PORT[$i]}; done
      for i in "${!EX_HOST[@]}"; do [ "${EX_HOST[$i]}" = "$x" ] && ap=${EX_PORT[$i]}; done
      if ! valid_name "$x" || [ -z "$ap" ] || [ "$x" = "$L" ]; then
        JOB[error]=invalid_request JOB[message]="--abandon-node $x: not a node of job $UUID"; finish fail
      fi
      for nip in "${NODE_IP_ARG[@]}"; do [ "${nip%%=*}" = "$x" ] && addr=${nip#*=}; done
      if ! ipv4_ok "$addr" && ! getent ahostsv4 "$addr" >/dev/null 2>&1; then
        [ "$CONFIRM_ABANDON_UNCHECKED" = 1 ] && { log "$x: not found on this server, abandoned unchecked (confirmed)"; continue; }
        JOB[error]=abandon_node_unchecked JOB[message]="$x is not found on this server (no address, and its name does not resolve here), so it cannot be checked that it is gone"
        JOB[error_action]=$(action_for abandon_node_unchecked); finish fail
      fi
      answered=""
      for port in $ap ${CMS_PORT:-}; do
        [[ $port =~ ^[0-9]{1,5}$ ]] || continue
        if out=$(LC_ALL=C LANG=C timeout 3 bash -c 'exec 3<>"/dev/tcp/$0/$1"' "$addr" "$port" 2>&1); then
          answered+="${answered:+, }port $port accepts connections"
        elif [[ $out == *refused* ]]; then
          answered+="${answered:+, }port $port refuses connections"
        fi
      done
      if [ -n "$answered" ]; then
        JOB[error]=abandon_node_alive JOB[message]="$x answers on the network ($addr: $answered), so it is not gone"
        JOB[error_action]=$(action_for abandon_node_alive); finish fail
      fi
    done
    # M48: an abandoned node that another node of the job still reaches (its ssh or manager port answers or refuses)
    # is not gone: only this server lost it. Refused before anything is undone
    reached=""
    for x in "${ABANDON[@]}"; do
      ap=22
      for i in "${!NEW_HOST[@]}"; do [ "${NEW_HOST[$i]}" = "$x" ] && ap=${NEW_PORT[$i]}; done
      for i in "${!EX_HOST[@]}"; do [ "${EX_HOST[$i]}" = "$x" ] && ap=${EX_PORT[$i]}; done
      for y in "${EX_HOST[@]}" "${NEW_HOST[@]}"; do
        is_abandoned "$y" && continue
        for port in $ap ${CMS_PORT:-}; do
          on_node "$y" 30 0 port_probe "$x" "$port" - "$TAG-abandon" || continue
          if [[ $OUT == *"TCP ok"* || $OUT == *"refused"* ]]; then reached="$y reaches $x (port $port)"; break 3; fi
        done
      done
    done
    if [ -n "$reached" ]; then
      JOB[error]=abandon_node_alive JOB[message]="$reached, so it is not gone (only this server does not reach it)"
      JOB[error_action]=$(action_for abandon_node_alive); finish fail
    fi
    JOB[abandoned_nodes]="${ABANDON[*]}"
    # lost-node checks of an abandoned node are dropped (nothing can be asked there)
    ln="" en=""
    for x in ${JOB[lost_nodes]:-}; do is_abandoned "$x" || ln+="${ln:+ }$x"; done
    IFS=';' read -ra e2 <<< "${JOB[lost_actions]:-}"
    for x in "${e2[@]}"; do [ -n "$x" ] && ! is_abandoned "${x%% *}" && en+="$x;"; done
    JOB[lost_nodes]=$ln JOB[lost_actions]=$en
    log "rollback without ${ABANDON[*]} (abandoned by the user): their undo lines are left"
  fi
  # files changed after the job: refused before anything is undone, unless the user confirmed (U25)
  JOB[changed_files]="" JOB[changed_kept]=""
  rb_changed
  if [ ${#RB_CHANGED[@]} -gt 0 ]; then
    if [ "$OVERWRITE_CHANGED" = 1 ]; then
      KEEP_TAG=$TAG.$(epoch)
      for x in "${RB_CHANGED[@]}"; do KEEP_CHANGED[$x]=1; done
      JOB[changed_files]="${RB_CHANGED[*]}"
    else
      JOB[changed_files]="${RB_CHANGED[*]}"
      JOB[error]=changed_after_job JOB[message]="changed after the job, so not put back: ${RB_CHANGED[*]}"
      JOB[error_action]=$(action_for changed_after_job)
      finish fail
    fi
  fi
  RB_NOTE=""
  # the step table as it was, put back with the job when a node check holds every undo back (rb_not_started)
  rm -f "$JOB_DIR/steps.before_rollback"; [ -s "$JOB_DIR/steps" ] && cp -f "$JOB_DIR/steps" "$JOB_DIR/steps.before_rollback"
  # step_no/step_name: the undo in hand, written by the rollback only (none from an earlier rollback)
  unset 'JOB[step_no]' 'JOB[step_name]'
  rollback_all; rb=$?
  # blocked before its first undo (a node where a command may still run holds every line back): nothing was sent, so
  # the rollback did not start and the job is left as it was (its status)
  if [ $rb = 2 ] && [ "$RB_BEGUN" = 0 ] && [ -s "$JOB_DIR/job.before_rollback" ]; then
    [ -s "$JOB_DIR/steps.before_rollback" ] && mv -f "$JOB_DIR/steps.before_rollback" "$JOB_DIR/steps"
    JOB[error]=${RB_BLOCK_REASON:-no_answer} JOB[message]=$RB_NOTE
    ag=""; rb_ever_undone && ag=again
    JOB[error_action]=$(blocked_action "$RB_BLOCK_NODE" "$(one_line "$RB_BLOCK_CMD" | cut -c1-200)" "${RB_BLOCK_REASON:-no_answer}" "$ag")
    finish rollback_blocked
  fi
  RB_BEGUN=1; rm -f "$JOB_DIR/job.before_rollback" "$JOB_DIR/inflight.before_rollback" "$JOB_DIR/steps.before_rollback"
  [ -n "${JOB[abandoned_actions]:-}" ] && JOB[message]="rolled back without ${ABANDON[*]}: what was left there is listed in abandoned"
  # undone, as after the automatic rollback: yes when every change is back (partly when abandoned nodes kept theirs),
  # partly when something of the job was undone (by this rollback or an earlier one), no when nothing was
  # the name files are back as the running cub_masters read them
  if [ $rb = 0 ]; then
    rb_check_ha && { rm -f "$JOB_DIR/restart_pending"; rb_result; [ -n "$RB_ACTION" ] && JOB[error_action]=$RB_ACTION
      JOB[undone]=yes; [ -n "${JOB[abandoned_actions]:-}" ] && JOB[undone]=partly; finish rolled_back; }
    JOB[undone]=partly
    rb_incomplete; JOB[message]="the changes were undone, but $RB_NOTE"; finish rollback_failed
  fi
  JOB[undone]=partly; rb_ever_undone || JOB[undone]=no
  [ $rb = 3 ] && { rb_cancelled; finish rollback_cancelled; }
  JOB[error]=rollback_incomplete; JOB[message]="some changes could not be undone${RB_FAILS:+: $RB_FAILS}${RB_NOTE:+; $RB_NOTE}"
  [ "${JOB[undone]}" = no ] && JOB[message]="nothing was undone yet${RB_FAILS:+: $RB_FAILS}${RB_NOTE:+; $RB_NOTE}"
  [ $rb = 2 ] && finish rollback_blocked
  rb_incomplete
  finish rollback_failed
fi
if [ "$ACTION" = cleanup ]; then
  # the old databases kept aside by a successful job: "kept" of its job file
  declare -A cl_bad=()
  NODE_LOCAL[$L]=1
  read -ra KEPT <<< "${JOB[kept]:-}"
  # the node scripts are checked before any of them runs; a node that fails keeps its folders (as a failed removal
  # does: the job stays successful, so the cleanup can be asked again), its reason in not_removed
  rb_cl_version || { JOB[error]=$FAIL_CODE JOB[message]=$FAIL_MSG JOB[error_action]=$(action_for "$FAIL_CODE"); finish fail; }
  for k in "${KEPT[@]}"; do
    h=${k%%:*}
    [ -n "${cl_bad[$h]+x}" ] || [ -n "${N_CUBRID[$h]:-}" ] || [ "$h" = "$L" ] && continue
    node_login_check "$h" || cl_bad[$h]=$FAIL_MSG
  done
  CL_BEGUN=1; rm -f "$JOB_DIR/job.before_cleanup"
  for k in "${KEPT[@]}"; do
    h=${k%%:*}; p=${k#*:}
    [[ $p == *".ha_add_nodes_"* ]] && valid_path "$p" || continue
    if [ -n "${cl_bad[$h]+x}" ]; then JOB[not_removed]="${JOB[not_removed]:+${JOB[not_removed]}; }$k (${cl_bad[$h]})"; continue; fi
    on_node "$h" 600 0 remove "$p"
  done
  finish success
fi

# jd_check_fail <what>: a check that failed, or comes next, while the job folder cannot be written (U15: its state and
# the nodes' answers have nowhere to go): job_dir_no_room, nothing was changed
jd_check_fail() {
  { [ "$JD_LOST" = 1 ] || jd_full; } || return 1
  FAIL_MSG="the job's folder cannot be written (the disk of $JOB_DIR is full or read-only), so $1 could not be done${FAIL_MSG:+: $FAIL_MSG}"
  FAIL_CODE=job_dir_no_room
}
# jd_after_checks: the checks went well but the job folder cannot be written now (U15: their answers came while there
# was room, or went to $TMPDIR): nothing was changed yet, so job_dir_no_room on the last check, not state_write_failed at
# the first change (T-0022)
jd_after_checks() {
  local k lc=-1
  for k in "${!S_ID[@]}"; do case ${S_ID[$k]} in precheck|node_check_*|preflight_*) lc=$k ;; esac; done
  [ "$lc" -ge 0 ] && { [ "$JD_LOST" = 1 ] || jd_full; } || return 0
  FAIL_CODE=job_dir_no_room
  FAIL_MSG="the job's folder cannot be written (the disk of $JOB_DIR is full or read-only), so the job cannot go on after the checks (nothing was changed)"
  step_set "$lc" failed "$FAIL_MSG"
  # no call failed: the failure names no command (not the last check's call, which went well)
  LAST_ACTION="" LAST_ARGS="" OUT=""
  fill_fail "$lc"
  JOB[error]=$FAIL_CODE; JOB[message]=$FAIL_MSG; JOB[error_action]=$(action_for "$FAIL_CODE")
  finish fail
}
# copybase_local: where this server keeps its log copies (S18 checks there which copy folders the job makes; a new
# node's replication log folder defaults to it)
copybase_local() {
  N_COPYBASE[$L]=$(conf_get "$CUBRID/conf/cubrid_ha.conf" "[common]" ha_copy_log_base)
  [ -z "${N_COPYBASE[$L]}" ] && [ "$(kv "${NODE_INFO[$L]}" CUBRID_DATABASES_GIVEN)" = no ] && N_COPYBASE[$L]=.
  N_COPYBASE[$L]=${N_COPYBASE[$L]:-$CUBRID_DATABASES}
}

# ------------------------------------------------ the check stages (check_server, check_node, check_options)
# One stage of the screen's steps each; nothing changes. The result goes to check.json besides the job file:
# {interface, stage, node, result, errors[{code,node,message,action}], warnings[{code,node,message}], info{...}}
CK_ERR=()   # "code<TAB>node<TAB>message"
ck_err() { CK_ERR+=("$1"$'\t'"$2"$'\t'"$3"); }
ck_info_server() {
  local h first=1 db st
  printf '{"state":%s,"master_host":%s,"ha_group":%s,"ha_port_id":%s,"ha_db_list":%s,"group_nodes":[' \
    "$(json_str "$LOCAL_STATE")" "$(json_str "$MASTER_HOST")" "$(json_str "$(list_group "$NODE_LIST")")" "$(json_str "$HA_PORT_ID")" \
    "$([ "$LOCAL_STATE" = single ] && echo '[]' || json_arr "${D[@]}")"
  if [ "$LOCAL_STATE" != single ]; then
    for h in $(list_hosts "$NODE_LIST"); do
      [ "$h" = "$L" ] && continue
      [ $first = 1 ] || printf ','; first=0
      printf '{"host":%s,"role":%s}' "$(json_str "$h")" "$(json_str "$([ "$h" = "$MASTER_HOST" ] && echo master || echo slave)")"
    done
    [ -z "$REPLICA_LIST" ] || for h in $(list_hosts "$REPLICA_LIST"); do
      [ "$h" = "$L" ] && continue
      [ $first = 1 ] || printf ','; first=0
      printf '{"host":%s,"role":"replica"}' "$(json_str "$h")"
    done
  fi
  printf '],"db_sizes":['
  first=1
  for db in "${D[@]}"; do
    [ $first = 1 ] || printf ','; first=0
    printf '{"db":%s,"bytes":%s}' "$(json_str "$db")" "${DB_BYTES[$db]:-0}"
  done
  printf '],"version":%s,"pk_check":[' "$(json_str "$VERSION")"
  first=1
  for db in "${D[@]}"; do
    st=${PK_STATUS[$db]:-}
    case $st in ok|partial|failed) ;; *) continue ;; esac
    [ $first = 1 ] || printf ','; first=0
    printf '{"db":%s,"state":%s,"tables":%s,"message":%s}' "$(json_str "$db")" "$(json_str "$st")" \
      "$(json_arr ${PK_TABLES[$db]:-})" "$(json_str "${PK_MSG[$db]:-}")"
  done
  printf ']}'
}
ck_info_node() {   # <host>
  local h=$1 ni=${NODE_INFO[$1]:-} first=1 p
  printf '{"host":%s,"login_shell":%s,"hostname":%s,"cubrid":%s,"cubrid_databases":%s,"version":%s,"script_version":%s,"use_user_hosts":%s,"paths":[' \
    "$(json_str "$h")" "$(json_str "$(kv "$ni" LOGIN_SHELL)")" "$(json_str "$(kv "$ni" HOSTNAME)")" "$(json_str "$(kv "$ni" CUBRID)")" \
    "$(json_str "$(kv "$ni" CUBRID_DATABASES)")" "$(json_str "$(kv "$ni" VERSION)")" "$(json_str "${N_SCRIPT_VERSION[$h]:-}")" \
    "$(json_str "$(is_yes "$(kv "$ni" USE_USER_HOSTS)" && echo yes || echo no)")"
  for p in "${PF_PATHS[@]}"; do
    [ "${p%%$'\t'*}" = "$h" ] || continue
    [ $first = 1 ] || printf ','; first=0
    IFS=$'\t' read -r _ path wr fb nb <<< "$p"
    printf '{"path":%s,"writable":%s,"free_bytes":%s,"need_bytes":%s}' "$(json_str "$path")" "$wr" "${fb:-0}" "${nb:-0}"
  done
  printf ']}'
}
ck_info_options() {
  printf '{"name_resolution":%s,"name_resolution_auto":%s,"name_nodes":%s,"hosts_table":%s,"full_restart":%s}' "$(json_str "$NAME_USED")" \
    "$(json_str "$(name_auto)")" "$(name_nodes_json)" "$(hosts_table_json)" "$([ "$FR_NEED" = 1 ] && echo true || echo false)"
}
write_check() {   # write_check <ok|fail>: check.json of this stage
  local stage=${ACTION#check_} node="" e c n m i first=1 tmp="$JOB_DIR/check.json.tmp"
  [ "$ACTION" = check_node ] && node="${NEW_HOST[0]:-${EX_HOST[0]:-}}"
  {
    printf '{"interface":%s,"stage":%s,"node":%s,"result":%s,"errors":[' "$(json_str "$INTERFACE_VERSION")" "$(json_str "$stage")" \
      "$(json_str "$node")" "$(json_str "$1")"
    for e in "${CK_ERR[@]}"; do
      c=${e%%$'\t'*}; e=${e#*$'\t'}; n=${e%%$'\t'*}; m=${e#*$'\t'}
      [ $first = 1 ] || printf ','; first=0
      printf '{"code":%s,"node":%s,"message":%s,"action":%s}' "$(json_str "$c")" "$(json_str "$n")" "$(json_str "$m")" "$(json_str "$(action_for "$c")")"
    done
    printf '],"warnings":%s,"info":' "$(warn_items_json)"
    case $stage in
      server) ck_info_server ;;
      node) ck_info_node "$node" ;;
      options) ck_info_options ;;
    esac
    printf '}\n'
  } > "$tmp" && mv -f "$tmp" "$JOB_DIR/check.json" || { rm -f "$tmp"; log "check.json could not be written"; }
}
# ck_end <ok|fail>: the job file's end with check.json first (fail: the first error is the job's error)
ck_end() {
  if [ "$1" = fail ]; then
    [ ${#CK_ERR[@]} -gt 0 ] || ck_err "${FAIL_CODE:-precheck_failed}" "" "${FAIL_MSG:-}"
    local e=${CK_ERR[0]}
    JOB[error]=${e%%$'\t'*}; e=${e#*$'\t'}; JOB[message]=${e#*$'\t'}; JOB[error_action]=$(action_for "${JOB[error]}")
    write_check fail
    finish fail
  fi
  write_check ok
  finish success
}
# ck_step <index> <command...>: one check as a step of the table; a failure ends the stage (its error, its node)
ck_step() {
  local i=$1 node
  shift
  node=${S_NODE[$i]}
  step_set "$i" running
  FAIL_CODE="" FAIL_MSG=""
  if ! jd_check_fail "${S_ID[$i]}${node:+ $node}" && "$@"; then
    step_set "$i" done
    [[ ${S_ID[$i]} == node_check_* ]] && nc_set "$node" ok ""
    return 0
  fi
  [ "$FAIL_CODE" = job_dir_no_room ] || jd_check_fail "${S_ID[$i]}${node:+ $node}"
  [ -n "$node" ] && [ "$node" != "$L" ] && nc_set "$node" "$FAIL_CODE" "$FAIL_MSG"
  step_set "$i" failed "$FAIL_MSG"
  fill_fail "$i"
  ck_err "$FAIL_CODE" "$node" "$FAIL_MSG"
  ck_end fail
}
ck_role_of() { local i; for i in "${!NEW_HOST[@]}"; do [ "${NEW_HOST[$i]}" = "$1" ] && echo "${NEW_ROLE[$i]}"; done; }
if [ "$ACTION" = check_server ] || [ "$ACTION" = check_node ] || [ "$ACTION" = check_options ]; then
  S_ID=(precheck) S_TITLE=("Check this server") S_NODE=("") S_DB=("") S_STATE=(running) S_DETAIL=("") S_STAGE=(S1)
  case $ACTION in
    check_server) S_ID+=(preflight_server); S_TITLE+=("Try the backup folder"); S_NODE+=("$L"); S_DB+=(""); S_STATE+=(pending); S_DETAIL+=(""); S_STAGE+=(S3) ;;
    check_node)
      ckh=${NEW_HOST[0]:-${EX_HOST[0]:-}}
      if [ ${#NEW_HOST[@]} -gt 0 ]; then S_ID+=(node_check_new); S_TITLE+=("Check a new node"); else S_ID+=(node_check_existing); S_TITLE+=("Check an existing node"); fi; S_NODE+=("$ckh"); S_DB+=(""); S_STATE+=(pending); S_DETAIL+=(""); S_STAGE+=(S2)
      if [ ${#NEW_HOST[@]} -gt 0 ]; then S_ID+=(preflight_new); S_TITLE+=("Try a transfer and the folders the restore writes"); S_NODE+=("$ckh"); S_DB+=(""); S_STATE+=(pending); S_DETAIL+=(""); S_STAGE+=(S3); fi ;;
    check_options)
      for h in "${EX_HOST[@]}"; do S_ID+=(node_check_existing); S_TITLE+=("Check an existing node"); S_NODE+=("$h"); S_DB+=(""); S_STATE+=(pending); S_DETAIL+=(""); S_STAGE+=(S2); done
      for h in "${NEW_HOST[@]}"; do S_ID+=(node_check_new); S_TITLE+=("Check a new node"); S_NODE+=("$h"); S_DB+=(""); S_STATE+=(pending); S_DETAIL+=(""); S_STAGE+=(S2); done ;;
  esac
  steps_write
  if ! st_precheck; then
    jd_check_fail "the check of this server"
    JOB[case]=$CASE_NO
    step_set 0 failed "$FAIL_MSG"
    fill_fail 0
    ck_err "$FAIL_CODE" "" "$FAIL_MSG"
    ck_end fail
  fi
  copybase_local
  step_set 0 done
  JOB[case]=$CASE_NO; JOB[db_names]="${D[*]}"; job_write
  ENV_FAIL_MSG=""
  for i in "${!S_ID[@]}"; do
    [ "$i" = 0 ] && continue
    if [ "$CANCEL" = 1 ]; then
      JOB[error]=cancelled JOB[message]="cancelled before ${S_ID[$i]}${S_NODE[$i]:+ ${S_NODE[$i]}}: nothing was changed"
      JOB[error_action]="Nothing was changed: check again when needed"; ck_err cancelled "" "${JOB[message]}"; write_check fail; finish cancelled
    fi
    h=${S_NODE[$i]}
    case ${S_ID[$i]} in
      preflight_server|preflight_new)
        # account or paths differ (S2): the folders are not tried, the refusal below says what differs
        [ ${#ENV_MISMATCH[@]} -gt 0 ] && break
        ck_step "$i" st_preflight "$h" ;;
      node_check_existing|node_check_new)
        if [[ " ${EX_HOST[*]} " == *" $h "* ]]; then ck_step "$i" st_node_check "$h" existing ""
        else ck_step "$i" st_node_check "$h" new "$(ck_role_of "$h")"
        fi ;;
    esac
  done
  if [ ${#ENV_MISMATCH[@]} -gt 0 ]; then
    for r in "${ENV_MISMATCH[@]}"; do
      h=${r%%$'\t'*}
      nc_set "$h" node_env_mismatch "$(env_mismatch_msg "$h")"
      [[ $'\n'"${seen_env:-}"$'\n' == *$'\n'"$h"$'\n'* ]] && continue
      seen_env+=$'\n'"$h"
      ck_err node_env_mismatch "$h" "$(env_mismatch_msg "$h")"
    done
    ck_end fail
  fi
  if [ "$ACTION" = check_options ]; then
    os_names_check || { ck_err "$FAIL_CODE" "$OS_NAME_NODE" "$FAIL_MSG"; [ -n "$OS_NAME_NODE" ] && [ "$OS_NAME_NODE" != "$L" ] && nc_set "$OS_NAME_NODE" "$FAIL_CODE" "$FAIL_MSG"; ck_end fail; }
    name_check
    archive_check
    fr_decide
    for e in "${NAME_ERRS[@]}"; do ck_err "${e%%$'\t'*}" "" "${e#*$'\t'}"; done
    [ -n "$FR_REFUSE" ] && ck_err restart_needed_for_names "" "$FR_REFUSE"
    [ ${#CK_ERR[@]} -eq 0 ] || ck_end fail
  fi
  ck_end ok
fi

# plan and run share the checks
S_ID=(precheck) S_TITLE=("Check this server") S_NODE=("") S_DB=("") S_STATE=(running) S_DETAIL=("") S_STAGE=(S1)
steps_write
if ! st_precheck; then
  jd_check_fail "the check of this server"
  JOB[error]=$FAIL_CODE; JOB[message]=$FAIL_MSG; JOB[case]=$CASE_NO
  step_set 0 failed "$FAIL_MSG"
  fill_fail 0
  finish fail
fi
copybase_local
build_steps
S_STATE[0]=done
steps_write
JOB[case]=$CASE_NO; JOB[db_names]="${D[*]}"; job_write
# the node checks (plan: only these, nothing changes)
ENV_FAIL_MSG=""
for i in "${!S_ID[@]}"; do
  case ${S_ID[$i]} in node_check_*|preflight_*) ;; *) continue ;; esac
  # row 381: a cancel between the checks (a plan too) ends the job here; nothing was changed
  if [ "$CANCEL" = 1 ]; then
    JOB[error]=cancelled JOB[message]="cancelled before ${S_ID[$i]}${S_NODE[$i]:+ ${S_NODE[$i]}}: nothing was changed on the nodes"
    JOB[error_action]="Nothing was changed: run the plan again when needed"; finish cancelled
  fi
  # account or paths differ (S2): the preflights are not tried; the plan lists every difference, then the refusal
  if [[ ${S_ID[$i]} == preflight_* ]] && [ ${#ENV_MISMATCH[@]} -gt 0 ]; then break; fi
  step_set "$i" running
  FAIL_CODE="" FAIL_MSG=""
  if ! jd_check_fail "${S_ID[$i]}${S_NODE[$i]:+ ${S_NODE[$i]}}" && run_step "$i"; then
    step_set "$i" done
    [[ ${S_ID[$i]} == node_check_* ]] && nc_set "${S_NODE[$i]}" ok ""
  else
    [ "$FAIL_CODE" = job_dir_no_room ] || jd_check_fail "${S_ID[$i]}${S_NODE[$i]:+ ${S_NODE[$i]}}"
    [ -n "${S_NODE[$i]}" ] && nc_set "${S_NODE[$i]}" "$FAIL_CODE" "$FAIL_MSG"
    step_set "$i" failed "$FAIL_MSG"
    fill_fail "$i"
    JOB[error]=$FAIL_CODE; JOB[message]=$FAIL_MSG; JOB[error_action]=$(action_for "$FAIL_CODE")
    [ "$FAIL_CODE" = cancelled ] && { JOB[error_action]="Cancelled during the checks: nothing on the nodes was changed"; finish cancelled; }
    finish fail
  fi
done
# names through the OS: every node has to find them (decided now that every node was read)
if [ ${#ENV_MISMATCH[@]} -eq 0 ] && ! os_names_check; then
  jd_check_fail "the name check${OS_NAME_NODE:+ on $OS_NAME_NODE}"
  # this server's failure goes on its own check (precheck), a node's on that node's check
  for i in "${!S_ID[@]}"; do
    if [ "$OS_NAME_NODE" = "$L" ]; then [ "${S_ID[$i]}" = precheck ] || continue
    else [[ ${S_ID[$i]} == node_check_* ]] && [ "${S_NODE[$i]}" = "$OS_NAME_NODE" ] || continue; fi
    step_set "$i" failed "$FAIL_MSG"; fill_fail "$i"
  done
  [ -n "$OS_NAME_NODE" ] && [ "$OS_NAME_NODE" != "$L" ] && nc_set "$OS_NAME_NODE" "$FAIL_CODE" "$FAIL_MSG"
  JOB[error]=$FAIL_CODE; JOB[message]=$FAIL_MSG; JOB[error_action]=$(action_for "$FAIL_CODE")
  finish fail
fi
jd_after_checks
if [ ${#ENV_MISMATCH[@]} -gt 0 ]; then
  ENV_FAIL_MSG=$(env_mismatch_msg)
  for r in "${ENV_MISMATCH[@]}"; do
    h=${r%%$'\t'*}
    nc_set "$h" node_env_mismatch "$(env_mismatch_msg "$h")"
  done
fi
name_check
archive_check
fr_decide
if [ "$FULL_RESTART" = 1 ] || [ ${#OLDREC[@]} -gt 0 ]; then
  # the step list with the full restart and the removal of an earlier node's records; the checks done so far keep
  # their states (the same first steps)
  ks=("${S_STATE[@]}") kd=("${S_DETAIL[@]}") ki=("${S_ID[@]}")
  build_steps
  for i in "${!ki[@]}"; do
    case ${ki[$i]} in precheck|node_check_*|preflight_*) S_STATE[$i]=${ks[$i]}; S_DETAIL[$i]=${kd[$i]} ;; esac
  done
  steps_write
fi
write_plan
if [ -n "$ENV_FAIL_MSG" ]; then
  JOB[error]=node_env_mismatch; JOB[message]=$ENV_FAIL_MSG; JOB[error_action]=$(action_for node_env_mismatch); finish fail
fi
if [ -n "$NAME_FAIL_CODE" ]; then
  # the plan holds the name table, so the screen shows what is missing
  JOB[error]=$NAME_FAIL_CODE; JOB[message]=$NAME_FAIL_MSG; JOB[error_action]=$(action_for "$NAME_FAIL_CODE"); finish fail
fi
if [ -n "$FR_REFUSE" ]; then
  JOB[error]=restart_needed_for_names; JOB[message]=$FR_REFUSE; JOB[error_action]=$(action_for restart_needed_for_names); finish fail
fi
if [ "$ACTION" = plan ]; then finish success; fi

if [ "$LOCAL_STATE" = single ]; then
  [ "$CONFIRM_RESTART" = 1 ] || { JOB[error]=confirm_master_restart; JOB[message]="the running databases restart: ${UP_BEFORE[*]:-none}"; JOB[error_action]=$(action_for confirm_master_restart); finish fail; }
  if [ ${#OTHERS_UP[@]} -ge 1 ] && [ "$CONFIRM_OTHERS" != 1 ]; then
    JOB[error]=confirm_other_db_restart; JOB[message]="also restart (staying single): ${OTHERS_UP[*]}"; JOB[error_action]=$(action_for confirm_other_db_restart); finish fail
  fi
fi

if [ "$START_HA" = 1 ] && [ "$CONFIRM_NEWDB" != 1 ]; then
  for h in "${NEW_HOST[@]}"; do
    if [ -n "${N_OTHERS_UP[$h]// /}" ]; then
      JOB[error]=confirm_new_node_db_restart; JOB[message]="$h: also restart (staying single): ${N_OTHERS_UP[$h]}"; JOB[error_action]=$(action_for confirm_new_node_db_restart); finish fail
    fi
  done
fi

if [ "$FULL_RESTART" = 1 ] && [ "$CONFIRM_FULL" != 1 ]; then
  JOB[error]=confirm_full_restart
  JOB[message]="every node of the HA group restarts (stop: $(fr_stop_order | sed "s/ $//"); start: $MASTER_HOST, the new nodes, then the others)"
  JOB[error_action]=$(action_for confirm_full_restart)
  finish fail
fi

# an earlier node of the same name left records: removed only when confirmed, with the dba password of each database
# that has an applied position to delete (asked before anything changes)
if [ ${#OLDREC[@]} -gt 0 ]; then
  if [ "$CONFIRM_OLDREC" != 1 ]; then
    JOB[error]=confirm_old_records_removal
    what=""
    for e in "${OLDREC[@]}"; do
      IFS=$'\x1f' read -r h role db x dir there rowp procs <<< "$e"
      w=""; [ "$there" = 1 ] && w="folder $dir"; [ -n "$rowp" ] && w+="${w:+, }applied position of $rowp in $db"
      what+="${what:+; }$h ($role): $w"
    done
    JOB[message]="an earlier node of the same name left these; they are removed before the backup: $what"
    JOB[error_action]=$(action_for confirm_old_records_removal); finish fail
  fi
  miss=""; for db in "${OLDREC_DBS[@]}"; do [ -n "${DBA_PW[$db]+x}" ] || miss+="${miss:+, }$db"; done
  if [ -n "$miss" ]; then
    JOB[error]=dba_password_needed; JOB[message]="the dba password of these databases is needed to delete the earlier node's applied positions: $miss"
    JOB[error_action]=$(action_for dba_password_needed); finish fail
  fi
  [ ${#OLDREC_DBS[@]} -eq 0 ] || command -v script >/dev/null 2>&1 || { JOB[error]=no_pty_tool; JOB[message]="this server has no script command (util-linux): csql cannot be given the dba password"; JOB[error_action]=$(action_for no_pty_tool); finish fail; }
else
  dba_pw_wipe
fi

# late_steps_only <index>: from that step on only tidying is left (cleanup)
late_steps_only() { local k; for (( k=$1; k<${#S_ID[@]}; k++ )); do case ${S_ID[$k]} in cleanup) ;; *) return 1 ;; esac; done; return 0; }
failed_at=-1
# before the first change: a job folder that filled since the checks refuses the job (nothing was changed yet)
[ "$ACTION" = run ] && jd_after_checks
for i in "${!S_ID[@]}"; do
  case ${S_ID[$i]} in precheck|node_check_*|preflight_*) continue ;; esac
  # also after a step that went well: removed temporary files may have let small state writes through
  if jd_full; then state_full; FAIL_CODE=state_write_failed; FAIL_MSG="the job's state could not be written (the disk of $JOB_DIR is full or read-only): stopped before ${S_ID[$i]}${S_NODE[$i]:+ ${S_NODE[$i]}} (step $((i + 1)))"; failed_at=$i; break; fi
  # M07: a cancel that comes when only the tidying steps are left (the changes are all done) is not taken
  if [ "$CANCEL" = 1 ] && [ "${CANCEL_IGNORED:-0}" = 0 ] && late_steps_only "$i"; then
    CANCEL_IGNORED=1 JOB[cancel_ignored]=yes; job_write
    log "cancel requested after the changes were done (at ${S_ID[$i]}): not taken, the job finishes"
  fi
  if [ "$CANCEL" = 1 ] && [ "${CANCEL_IGNORED:-0}" = 0 ]; then
    FAIL_CODE=cancelled; FAIL_MSG="cancelled before ${S_ID[$i]}${S_NODE[$i]:+ ${S_NODE[$i]}}${S_DB[$i]:+ ${S_DB[$i]}} (step $((i + 1)))"
    # the background heartbeat starts sent by the steps before are ended below (as after a failure)
    failed_at=$i; break
  fi
  step_set "$i" running
  log "step $((i + 1))/${#S_ID[@]} ${S_ID[$i]}${S_NODE[$i]:+ [${S_NODE[$i]}]}${S_DB[$i]:+ [${S_DB[$i]}]}"
  FAIL_CODE="" FAIL_MSG=""
  if master_guard "$i" && run_step "$i"; then
    step_set "$i" done
    rec_hashes "$((i + 1))"
    if [ "${S_ID[$i]}" = convert_start_others ]; then
      JOB[convert_done]=1 JOB[convert_last]=$((i + 1)); CONVERT_LAST=$((i + 1)); job_write
      printf 'C\t%s\n' "$CONVERT_LAST" >> "$UNDO" || UNDO_FAILED=1
    fi
    continue
  fi
  if state_failed || ! job_dir_ok; then
    # U15: the job folder cannot be written (a call's answer had nowhere to go): that is the cause; a command that may
    # still run there is checked by the rollback first, as for a lost connection
    state_full
    if [ "$NO_RESULT" = 1 ] && may_still_run "${LAST_ACTION#* }"; then
      lost_add "${LAST_ACTION%% *}" "$(last_call)"
    fi
    FAIL_MSG="the job's folder cannot be written (the disk of $JOB_DIR is full or read-only), so ${S_ID[$i]}${S_NODE[$i]:+ ${S_NODE[$i]}} could not be followed: $FAIL_MSG"
    FAIL_CODE=state_write_failed
  elif [ "$CANCEL" = 1 ] && { [ "$FAIL_CODE" = cancelled ] || [ "$CANCEL_KILLED" = 1 ]; }; then
    # ended by the cancel (a start it waited for was ended there): cancelled, also when the call that ended it got no
    # answer (left_starting <node>:unknown; start_kill put the node in lost_nodes: the rollback checks it first)
    FAIL_CODE=cancelled
  elif [ "$FAIL_CODE" = master_changed ]; then :
  elif [ "$FAIL_CODE" = master_start_stalled ]; then
    # the step's own finding: the old master did not become active (a status call without an answer counts as no
    # change). The code stays, so nothing is undone automatically (that would start the other nodes first); a last
    # call that got no answer is told in the message
    if [ "$TIMED_OUT" = 1 ] || [ "$NO_RESULT" = 1 ]; then
      why="got no answer"; [ "$TIMED_OUT" = 1 ] && why="got no answer in time"; [ "$CONN_LOST" = 1 ] && why="got no answer (the connection broke)"
      FAIL_MSG+="; the last call to ${LAST_ACTION%% *} (${LAST_ACTION#* }) $why"
    fi
  elif [ "$UNSENT_NO_ANSWER" = 1 ]; then
    # the node did not answer before anything was sent there: nothing can still run (no_answer, not no_response)
    FAIL_CODE=no_answer; FAIL_MSG="no answer in time from ${LAST_ACTION%% *} before ${LAST_ACTION#* } was sent (nothing was started there): $FAIL_MSG"
  elif [ "$TIMED_OUT" = 1 ]; then
    if may_still_run "${LAST_ACTION#* }"; then FAIL_CODE=no_response; FAIL_MSG="no answer in time: $FAIL_MSG"
      # as for a broken connection: a later rollback checks first that the command no longer runs there
      lost_add "${LAST_ACTION%% *}" "$(last_call)"
    else FAIL_CODE=no_answer; FAIL_MSG="no answer in time from ${LAST_ACTION%% *} (${LAST_ACTION#* }), taken as a lost connection: $FAIL_MSG"
    fi
  elif [ "$CONN_LOST" = 1 ] && [ "${LAST_ACTION#* }" = watch ]; then
    # the connection to a stopped node of the group, watched while the old master was not active, is gone (M-03):
    # nothing of the job runs there, but the rollback cannot log in there again: blocked as well
    FAIL_CODE=connection_lost; STOP_BLOCKED=1
    lost_add "${LAST_ACTION%% *}" "$(last_call)"
  elif [ "$NO_RESULT" = 1 ] && [ "$MAY_HAVE_RUN" = 1 ] && may_still_run "${LAST_ACTION#* }"; then
    # a lost connection, or another ssh failure, under a command that may still run there (V6): blocked
    FAIL_CODE=connection_lost; [ "$CONN_LOST" = 1 ] || FAIL_CODE=ssh_failed
    STOP_BLOCKED=1
    # added to what is there (the nodes started with the old master whose stop got no answer, fr_wait_master)
    lost_add "${LAST_ACTION%% *}" "$(last_call)"
    FAIL_MSG="no result from ${LAST_ACTION%% *} while ${LAST_ACTION#* } ran; it may still be running there: $FAIL_MSG"
  elif [ "$NO_RESULT" = 1 ]; then
    # a quick command: rolled back; a node whose connection is gone keeps its lines for a later rollback
    if [ "$CONN_LOST" = 1 ]; then FAIL_CODE=connection_lost; lost_add "${LAST_ACTION%% *}" "$(last_call)"
    else FAIL_CODE=ssh_failed
    fi
  fi
  [ "$UNDO_FAILED" = 1 ] && { FAIL_CODE=undo_write_failed; FAIL_MSG="cannot write the undo log $UNDO (the list of changes may be incomplete): $FAIL_MSG"; }
  case $FAIL_CODE in no_response|connection_lost|ssh_failed|undo_write_failed|master_changed|master_start_stalled|state_write_failed) ;; *)
    [ "$CANCEL" = 1 ] && { FAIL_CODE=cancelled; FAIL_MSG="cancelled during ${S_ID[$i]}${FAIL_MSG:+ ($FAIL_MSG)}"; } ;;
  esac
  step_set "$i" failed "$FAIL_MSG"
  failed_at=$i
  break
done
RUN_DONE=1

# stopped (a cancel or a failure) after background heartbeat starts of the full restart were sent and before their end
# was read: they are ended now (left_starting; a node whose start could not be ended goes into lost_nodes, so a
# rollback checks it first), so none runs unwatched and no undo stops a node while its start still runs. Not after
# master_start_stalled: the old master is left as it is there (the nodes started with it were stopped)
if [ "$failed_at" -ge 0 ] && [ ${#BG_PENDING[@]} -gt 0 ] && [ "$FAIL_CODE" != master_start_stalled ]; then
  # (also with the job folder full: the start is ended all the same; left_starting may then not be written)
  log "stopped: the heartbeat starts sent before (${!BG_PENDING[*]}) are ended unless they have ended"
  ls0=${JOB[left_starting]:-}
  bg_pending_kill
  FAIL_MSG+="; the heartbeat starts sent before: $BGK_NOTE"
  [ "${JOB[left_starting]:-}" = "$ls0" ] || FAIL_MSG+=" (left: ${JOB[left_starting]})"
fi

if [ "$failed_at" -lt 0 ]; then
  # the copies of the edited files (<file>.bak.<job>.<step>) stay for reference
  log "completed"
  finish success
fi

JOB[error]=$FAIL_CODE; JOB[message]=$FAIL_MSG; job_write
# the old master did not become active: nothing is undone on top of it (the undo would start the other nodes)
# a full job folder (state_write_failed): nothing is undone on top of it either (the undo log is written there too)
if [ "$AUTO_ROLLBACK" = 0 ] || [ "$FAIL_CODE" = master_start_stalled ] || [ "$FAIL_CODE" = state_write_failed ]; then
  # stop where it failed: report the step, the cause and everything changed so far; undo only on request
  if [ "$AUTO_ROLLBACK" = 1 ]; then
    JOB[auto_rollback_result]=not_run; JOB[auto_rollback_note]=$AR_STALLED_WHY
    [ "$FAIL_CODE" = state_write_failed ] && JOB[auto_rollback_note]=$AR_STATE_WHY
  fi
  report_stop "$failed_at"
  [ "$FAIL_CODE" = cancelled ] && finish cancelled
  finish fail
fi
if [ "$FAIL_CODE" = no_response ] || [ "${STOP_BLOCKED:-0}" = 1 ]; then
  # a command did not come back and may still run: nothing is undone on top of it; the user checks the node
  # and calls rollback. Reported as a stop without the automatic rollback: the changes
  # so far and the command that may still run (remote_maybe_running)
  report_stop "$failed_at"
  JOB[undone]=no JOB[auto_rollback_result]=rollback_blocked JOB[auto_rollback_note]=$AR_BLOCKED_WHY
  # the job's connection to that node is gone (M-03: connection_lost): the rollback needs the passwords again there
  if [ "$CONN_LOST" = 1 ]; then
    RB_BLOCK_REASON=${RB_BLOCK_REASON:-connection_gone}
    if [ "${LAST_ACTION#* }" = watch ]; then
      JOB[auto_rollback_note]="connection_gone: the connection to ${LAST_ACTION%% *} (stopped by the job, watched while the old master was not active) broke, and the automatic rollback cannot log in to that node again (the passwords are used once for the logins and not kept): nothing is undone; roll this job back with the passwords (rollback_blocked)"
    else
      JOB[auto_rollback_note]="connection_gone: the connection to ${LAST_ACTION%% *} broke while ${LAST_ACTION#* } may still run there, and the automatic rollback cannot log in to that node again (the passwords are used once for the logins and not kept): nothing is undone; roll this job back with the passwords (rollback_blocked)"
    fi
  fi
  RB_BLOCK_REASON=${RB_BLOCK_REASON:-no_answer}
  finish rollback_blocked
fi
fill_fail "$failed_at"
write_changes "$((failed_at + 1))"
# a file the job changed was changed again since (U25): nothing is undone automatically, the user decides
rb_changed
if [ ${#RB_CHANGED[@]} -gt 0 ]; then
  JOB[changed_files]="${RB_CHANGED[*]}" JOB[undone]=no JOB[auto_rollback_result]=not_run
  JOB[auto_rollback_note]="$AR_CHANGED_WHY (${RB_CHANGED[*]})"
  JOB[error_action]="Nothing was undone automatically. $(action_for changed_after_job)"
  finish fail
fi
JOB[undone]=yes
RB_NOTE=""
rollback_all; rb=$?
if [ $rb = 0 ]; then
  if ! rb_check_ha; then
    JOB[message]="$FAIL_MSG; undone, but $RB_NOTE"; JOB[undone]=partly JOB[auto_rollback_result]=rollback_failed
    JOB[rollback_failed_node]=$RB_FAIL_NODE JOB[rollback_failed_command]=$RB_FAIL_CMD JOB[rollback_failed_output]=$RB_FAIL_OUT
    # as a rollback by hand in the same case (rollback_incomplete): HA runs again there, then the job is rolled back
    # once more (the error stays the run's own cause)
    JOB[error_action]="Every change was undone automatically, but HA does not run on ${RB_HA_NODES:-$RB_FAIL_NODE}: check there why (cubrid heartbeat status, the logs in \$CUBRID/log) and start it with cubrid heartbeat start in a shell there, then roll this job back (it only checks HA again)"
    finish rollback_failed
  fi
  rm -f "$JOB_DIR/restart_pending"
  JOB[auto_rollback_result]=rolled_back
  rb_result
  JOB[error_action]="Everything this job changed was undone automatically. $(action_for "$FAIL_CODE")${RB_ACTION:+. $RB_ACTION}"
  [ "$FAIL_CODE" = cancelled ] && JOB[error_action]="Cancelled: everything this job changed was undone automatically${RB_ACTION:+. $RB_ACTION}"
  [ "$FAIL_CODE" = cancelled ] && finish cancelled
  finish fail
fi
# nothing undone (cancelled, blocked or failed at its first undo): no
JOB[undone]=partly; [ "$RB_DONE_N" = 0 ] && JOB[undone]=no
if [ $rb = 3 ]; then
  JOB[auto_rollback_result]=rollback_cancelled
  rb_cancelled auto
  finish rollback_cancelled
fi
[ -n "$RB_FAILS$RB_NOTE" ] && JOB[message]="$FAIL_MSG; could not undo${RB_FAILS:+: $RB_FAILS}${RB_NOTE:+; $RB_NOTE}"
if [ $rb = 2 ]; then
  JOB[auto_rollback_result]=rollback_blocked
  if [ "$RB_BLOCK_REASON" = connection_gone ]; then JOB[auto_rollback_note]=$AR_GONE_WHY; else JOB[auto_rollback_note]=$AR_BLOCKED_WHY; fi
  finish rollback_blocked
fi
JOB[auto_rollback_result]=rollback_failed
JOB[rollback_failed_node]=$RB_FAIL_NODE JOB[rollback_failed_command]=$RB_FAIL_CMD JOB[rollback_failed_output]=$RB_FAIL_OUT
finish rollback_failed
}

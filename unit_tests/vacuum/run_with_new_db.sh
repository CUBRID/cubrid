#!/bin/bash
#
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

# Runs a stand-alone test binary with the name of a database created only for it. The database and its registry live
# in a temporary directory that is removed afterwards, so the databases of $CUBRID_DATABASES are not touched.

set -euo pipefail

test_binary="${1:?test binary required}"
: "${CUBRID:?CUBRID must be set to an installation of this build}"
if [[ ! -x "$CUBRID/bin/cubrid" ]]; then
  echo "$CUBRID/bin/cubrid not found: install this build before running the test" >&2
  exit 1
fi

# createdb and the test binary find the libraries of this build by their run paths, which LD_LIBRARY_PATH overrides
unset LD_LIBRARY_PATH

work_dir=$(mktemp -d)
trap 'rm -rf "${work_dir:?}"' EXIT
cd "$work_dir"

export CUBRID_DATABASES="$work_dir"
"$CUBRID/bin/cubrid" createdb --db-volume-size=20M --log-volume-size=20M unittestdb en_US.utf8
"$test_binary" unittestdb

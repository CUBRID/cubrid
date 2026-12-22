/*
 *
 * Copyright (c) 2016 CUBRID Corporation.
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * - Redistributions of source code must retain the above copyright notice,
 *   this list of conditions and the following disclaimer.
 *
 * - Redistributions in binary form must reproduce the above copyright notice,
 *   this list of conditions and the following disclaimer in the documentation
 *   and/or other materials provided with the distribution.
 *
 * - Neither the name of the <ORGANIZATION> nor the names of its contributors
 *   may be used to endorse or promote products derived from this software without
 *   specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED
 * WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT,
 * INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA,
 * OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 * WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
 * OF SUCH DAMAGE.
 *
 */

package com.cubrid.jsp.data;

import java.util.ArrayList;
import java.util.List;

public class CompileRequest {

    public static final int PLCSQL_COMPILE_TYPE_SP = 1;
    public static final int PLCSQL_COMPILE_TYPE_PKG_SPEC = 2;
    public static final int PLCSQL_COMPILE_TYPE_PKG_BODY = 3;

    public int type = 0;
    public String code = null;
    public String bodyCode = null;
    public String owner = null;
    public String mode = null;

    // lines before the code of the user, which the compiler subtracts from the lines it reports
    public int lineOffset = 0;

    // correlation names of a trigger declared at the top of the procedure, such as OBJ and NEW.
    // With them, the code is only checked, and the fields of the names it reads are reported.
    public List<String> correlationNames = new ArrayList<>();

    public CompileRequest(CUBRIDUnpacker unpacker) {
        type = unpacker.unpackInt();
        switch (type) {
            case PLCSQL_COMPILE_TYPE_SP:
                code = unpacker.unpackCString();
                owner = unpacker.unpackCString();
                mode = unpacker.unpackCString();
                lineOffset = unpacker.unpackInt();

                long n = unpacker.unpackBigint(); // the engine packs the size of a vector as a
                // bigint
                for (long i = 0; i < n; i++) {
                    correlationNames.add(unpacker.unpackCString());
                }
                break;

            case PLCSQL_COMPILE_TYPE_PKG_SPEC:
                code = unpacker.unpackCString();
                bodyCode = unpacker.unpackCString();
                owner = unpacker.unpackCString();
                mode = unpacker.unpackCString();
                break;

            case PLCSQL_COMPILE_TYPE_PKG_BODY:
                bodyCode = unpacker.unpackCString();
                owner = unpacker.unpackCString();
                mode = unpacker.unpackCString();
                break;
        }
    }
}

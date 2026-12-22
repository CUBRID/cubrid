/*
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

package com.cubrid.plcsql.compiler.ast;

import java.sql.*;
import java.util.Locale;
import org.antlr.v4.runtime.ParserRuleContext;

public abstract class Unit extends AstNode {

    public final boolean connectionRequired;
    public final String owner;

    public Unit(ParserRuleContext ctx, boolean connectionRequired, String owner) {
        super(ctx);

        this.connectionRequired = connectionRequired;
        this.owner = owner;
    }

    public abstract String getClassName();

    // Injective, length-prefixed encoding of (owner, name) into a Java class name:
    //   <kind>_<ownerLen>_<owner>_<name>
    protected static String encodeClassName(String kind, String owner, String name) {
        return String.format("%s_%d_%s_%s", kind, owner.length(), owner, name);
    }

    // The inverse of encodeClassName (): the <owner>.<name> of the unit of a generated class, in
    // lowercase as the server prints it, to show to users instead of the class name.
    //   com.cubrid.plcsql.generated.Pckg_3_DBA_PZ$Inner -> dba.pz
    public static String decodeClassName(String className) {
        String s = className.substring(className.lastIndexOf('.') + 1);
        int dollar = s.indexOf('$');
        if (dollar >= 0) {
            s = s.substring(0, dollar);
        }
        s = s.substring(s.indexOf('_') + 1); // 3_DBA_PZ
        int sep = s.indexOf('_');
        int len = Integer.parseInt(s.substring(0, sep));
        String owner = s.substring(sep + 1, sep + 1 + len);
        String name = s.substring(sep + 2 + len);
        return (owner + "." + name).toLowerCase(Locale.ROOT);
    }
}

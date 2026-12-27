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

import com.cubrid.plcsql.compiler.antlrgen.PlcParser.Default_value_partContext;
import com.cubrid.plcsql.compiler.serverapi.ServerConstants;
import com.cubrid.plcsql.compiler.visitor.AstVisitor;
import org.antlr.v4.runtime.ParserRuleContext;
import org.antlr.v4.runtime.misc.Interval;

public class DeclParamIn extends DeclParam {

    public boolean hasDefault() {
        return hasDefault;
    }

    private boolean hasDefault;
    public Expr defaultVal; // a routine parameter gets it when the routine declaration is visited

    // a parameter of a routine in a package body that omits the default value of the parameter in
    // the package specification takes it
    public void inheritDefault(DeclParamIn spec) {
        hasDefault = true;
        defaultVal = spec.defaultVal;
    }

    @Override
    public <R> R accept(AstVisitor<R> visitor) {
        return visitor.visitDeclParamIn(this);
    }

    public DeclParamIn(
            ParserRuleContext ctx,
            String name,
            String comment,
            TypeSpec typeSpec,
            boolean hasDefault,
            Expr defaultVal) {
        super(ctx, name, comment, typeSpec);
        this.hasDefault = hasDefault;
        this.defaultVal = defaultVal;
    }

    @Override
    public String kind() {
        return "in-parameter";
    }

    @Override
    public boolean equals(Object o) {
        if (o == null || o.getClass() != DeclParamIn.class) {
            return false;
        }

        DeclParamIn other = (DeclParamIn) o;
        return this.name.equals(other.name) && this.typeSpec.isSameAs(other.typeSpec);
    }

    @Override
    public int hashCode() {
        return name.hashCode() + typeSpec.type.hashCode();
    }

    @Override
    public String toJavaSignature() {
        return String.format("%s", typeSpec.type.fullJavaType);
    }

    @Override
    public int getMode() {
        return ServerConstants.SP_PARAM_MODE_IN;
    }

    @Override
    public String getDefaultValStr() {
        if (defaultVal == null) {
            return null;
        }

        // the text as written, which the server parses and evaluates as an SQL expression
        // (getText () would join the tokens without the spaces between them). A parenthesized
        // DEFAULT is visited as the expression in the parentheses (see visitParen_exp), but the
        // parentheses are a part of it: the server evaluates it at each call only with them.
        ParserRuleContext c = defaultVal.ctx;
        for (ParserRuleContext p = c; p != null; p = p.getParent()) {
            if (p.getParent() instanceof Default_value_partContext) {
                c = p;
                break;
            }
        }
        return c.start
                .getInputStream()
                .getText(Interval.of(c.start.getStartIndex(), c.stop.getStopIndex()));
    }
}

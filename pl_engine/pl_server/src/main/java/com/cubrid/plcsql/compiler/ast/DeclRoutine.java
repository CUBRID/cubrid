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

import com.cubrid.jsp.data.CompileResponse;
import com.cubrid.jsp.data.DBType;
import com.cubrid.plcsql.compiler.Misc;
import com.cubrid.plcsql.compiler.antlrgen.PlcParser;
import com.cubrid.plcsql.compiler.ast.loopOpt.LocalRoutineCall;
import com.cubrid.plcsql.compiler.ast.loopOpt.SqlUse;
import com.cubrid.plcsql.compiler.error.SemanticError;
import com.cubrid.plcsql.compiler.serverapi.ServerConstants;
import com.cubrid.plcsql.compiler.type.Type;
import java.util.Locale;
import java.util.Set;
import java.util.Stack;
import org.antlr.v4.runtime.ParserRuleContext;
import org.antlr.v4.runtime.tree.ParseTree;

public abstract class DeclRoutine extends Decl {

    public static final int DIRECTIVE_AUTHID_CALLER = 1;
    public static final int DIRECTIVE_DETERMINISTIC = (1 << 1);
    public static final int DIRECTIVE_PARALLEL_ENABLE = (1 << 2);

    // not contained in a loop but reachable from it including the case of (mutually) recursive
    // calls
    public boolean calledFromLoop;

    public void markAsCalledFromLoop() {

        // Calls to DBMS_OUTPUT package members are deemed local routine calls (TODO: fix)
        // and the bogus declarations of DBMS_OUTPUT package members in SymbolStack do not have
        // loopOptimizables
        if (loopOptimizables == null) {
            return;
        }

        // must be marked only once
        if (calledFromLoop) {
            return;
        }

        if (sqlUsesOfTopLevel != null) {
            // a top level routine runs in a new Java method frame per call, so marking its sql uses
            // for being called from a loop or a cycle has no performance benefit
            return;
        }

        calledFromLoop = true; // mark as reachable from at least one loop

        for (SqlUse n : loopOptimizables.sqlUses) {
            n.markAsReachableFromLoop();
        }

        // recursively mark the reachable local routine calls
        for (LocalRoutineCall lrc : loopOptimizables.localRoutineCalls) {
            lrc.getDecl().markAsCalledFromLoop();
        }
    }

    public DeclRoutine visitToFindRecursiveCalls(Stack<DeclRoutine> calls) {

        // Calls to DBMS_OUTPUT package members are deemed local routine calls (TODO: fix)
        // and the bogus declarations of DBMS_OUTPUT package members in SymbolStack do not have
        // loopOptimizables
        if (loopOptimizables == null) {
            return null;
        }

        if (calledFromLoop) {
            // already marked
            return null;
        }

        if (sqlUsesOfTopLevel != null) {
            // optimizing sql uses in a cycle containing a top level routine
            // does not have a performance benefit
            return null;
        }

        if (calls.indexOf(this) >= 0) {
            return this;
        }

        calls.push(this);
        int callsSize = calls.size();

        int lowestIndex = -1;
        DeclRoutine lowestRecCallHead = null;

        for (LocalRoutineCall lrc : loopOptimizables.localRoutineCalls) {

            DeclRoutine r = lrc.getDecl().visitToFindRecursiveCalls(calls);
            if (r != null) {
                // this routine is on a loop of recursive calls

                markAsCalledFromLoop();

                int indexOfRinCalls = calls.indexOf(r);
                if (indexOfRinCalls < callsSize - 1) {
                    // only when the head is lower than this routine.

                    if (lowestRecCallHead == null) {
                        // never set
                        lowestRecCallHead = r;
                        lowestIndex = indexOfRinCalls;
                    } else if (indexOfRinCalls < lowestIndex) {
                        // lower one found
                        lowestRecCallHead = r;
                        lowestIndex = indexOfRinCalls;
                    }
                }
            }
        }

        calls.pop();

        return lowestRecCallHead;
    }

    public Set<SqlUse> sqlUsesOfTopLevel;
    public StmtLoop.LoopOptimizables loopOptimizables;
    public final boolean isPublic;
    public final NodeList<DeclParam> paramList;
    public int directive; // a body declaration takes it from the specification: see givesBodyOf
    public final TypeSpec retTypeSpec;
    public NodeList<Decl> decls;
    public Body body;
    public int sqlDataAccess;

    public DeclRoutine(
            ParserRuleContext ctx,
            String name,
            String comment,
            Set<SqlUse> sqlUsesOfTopLevel,
            StmtLoop.LoopOptimizables loopOptimizables,
            boolean isPublic,
            NodeList<DeclParam> paramList,
            int directive,
            TypeSpec retTypeSpec,
            NodeList<Decl> decls,
            Body body) {
        super(ctx, name, comment);

        this.sqlUsesOfTopLevel = sqlUsesOfTopLevel;
        this.loopOptimizables = loopOptimizables;
        this.isPublic = isPublic;
        this.paramList = paramList;
        this.directive = directive;
        this.retTypeSpec = retTypeSpec;
        this.decls = decls;
        this.body = body;
    }

    public String getJavaSignature() {
        String ret;
        if (paramList == null) {
            ret = String.format("%s()", name);
        } else {
            boolean first = true;
            StringBuffer sbuf = new StringBuffer();
            for (DeclParam dp : paramList.nodes) {
                if (first) {
                    first = false;
                } else {
                    sbuf.append(",");
                }

                sbuf.append(dp.toJavaSignature());
            }

            ret = String.format("%s(%s)", name, sbuf.toString());
        }

        if (retTypeSpec == null) {
            return ret;
        } else {
            return (ret + " return " + retTypeSpec.type.fullJavaType);
        }
    }

    @Override
    public boolean lackOfBody() {
        return body == null && bodyDecl == null;
    }

    public boolean hasTimestampParam() {

        if (paramList != null) {
            for (DeclParam dp : paramList.nodes) {
                if (dp.typeSpec.type == Type.TIMESTAMP) {
                    return true;
                }
            }
        }

        return false;
    }

    public String getDeclBlockName() {
        // name came from Misc.getNormalizedText (), so case-convert it back the same way
        return name.toLowerCase(Locale.ROOT) + '_' + (scope.level + 1);
    }

    public boolean isProcedure() {
        return (retTypeSpec == null);
    }

    @Override
    public void addAsPkgItem(CompileResponse resp) {

        int sda = ServerConstants.SP_SQL_TYPE_NO_SQL;
        if (body != null) {
            sda = sqlDataAccess;
        } else if (bodyDecl != null) {
            sda = ((DeclRoutine) bodyDecl).sqlDataAccess;
        } else {
            // NOTE: a forward decl of routine in a package without a body decl is allowed to
            // create.
            // but, invoking it results in an error at runtime.
        }

        CompileResponse.PkgSp pkgSp =
                new CompileResponse.PkgSp(
                        getJavaSignature(),
                        name,
                        isProcedure()
                                ? ServerConstants.SP_TYPE_PROCEDURE
                                : ServerConstants.SP_TYPE_FUNCTION,
                        isProcedure() ? 0 : getRetDbType(),
                        directive,
                        sda,
                        comment);

        for (DeclParam dp : paramList.nodes) {
            pkgSp.addArg(
                    dp.name,
                    dp.typeSpec.type.dbType,
                    dp.getMode(),
                    dp.getDefaultValStr(),
                    dp.comment);
        }

        resp.addPkgSp(pkgSp);
    }

    private int getRetDbType() {
        if (retTypeSpec.type == Type.SYS_REFCURSOR) {
            // as the return type SYS_REFCURSOR of stored functions
            return DBType.DB_RESULTSET;
        } else {
            return retTypeSpec.type.dbType;
        }
    }

    private boolean hasBodyText() {
        return ((PlcParser.Routine_declContext) ctx).body() != null;
    }

    private PlcParser.Routine_headerContext getHeaderCtx() {
        return ((PlcParser.Routine_declContext) ctx).routine_header();
    }

    private static ParseTree getTypeSpecCtx(DeclParam dp) {
        if (dp.ctx instanceof PlcParser.Parameter_inContext) {
            return ((PlcParser.Parameter_inContext) dp.ctx).type_spec();
        } else {
            return ((PlcParser.Parameter_outContext) dp.ctx).type_spec();
        }
    }

    private static String getDefaultText(DeclParam dp) {
        return Misc.getNormalizedText(
                ((PlcParser.Parameter_inContext) dp.ctx).default_value_part().expression());
    }

    // whether the header of this routine in the package body matches that of spec in the package
    // specification. As in Oracle, the parameter names, modes and types and the return type must be
    // the same, while the IN mode may be implicit, IN OUT and INOUT are the same, and := and
    // DEFAULT
    // are the same. The default values, AUTHID, DETERMINISTIC and PARALLEL_ENABLE may be given only
    // in the specification, and the body takes them from it (see givesBodyOf), but if the body
    // gives
    // them, they must mean the same as in the specification (AUTHID OWNER and AUTHID DEFINER are
    // the
    // same, as are AUTHID CALLER and AUTHID CURRENT_USER). Comments of the routine and of its
    // parameters need not match.
    private boolean headerMatches(DeclRoutine spec) {

        if (paramList.nodes.size() != spec.paramList.nodes.size()) {
            return false;
        }
        for (int i = 0; i < paramList.nodes.size(); i++) {
            DeclParam bp = paramList.nodes.get(i);
            DeclParam sp = spec.paramList.nodes.get(i);
            if (!bp.name.equals(sp.name)
                    || bp.getMode() != sp.getMode()
                    || !Misc.getNormalizedText(getTypeSpecCtx(bp))
                            .equals(Misc.getNormalizedText(getTypeSpecCtx(sp)))) {
                return false;
            }
            if (bp.hasDefault()
                    && (!sp.hasDefault() || !getDefaultText(bp).equals(getDefaultText(sp)))) {
                return false;
            }
        }

        PlcParser.Routine_headerContext b = this.getHeaderCtx();
        PlcParser.Routine_headerContext s = spec.getHeaderCtx();
        if (b.type_spec() != null
                && !Misc.getNormalizedText(b.type_spec())
                        .equals(Misc.getNormalizedText(s.type_spec()))) {
            return false;
        }
        if (!b.authid_spec().isEmpty()
                && (directive & DIRECTIVE_AUTHID_CALLER)
                        != (spec.directive & DIRECTIVE_AUTHID_CALLER)) {
            return false;
        }
        if (!b.deterministic_spec().isEmpty()
                && (directive & DIRECTIVE_DETERMINISTIC)
                        != (spec.directive & DIRECTIVE_DETERMINISTIC)) {
            return false;
        }
        if (!b.parallel_enable_spec().isEmpty()
                && (spec.directive & DIRECTIVE_PARALLEL_ENABLE) == 0) {
            return false;
        }

        return true;
    }

    @Override
    public boolean givesBodyOf(Decl d) {

        if (d == null || this.getClass() != d.getClass() || !this.name.equals(d.name)) {
            return false;
        }

        DeclRoutine other = (DeclRoutine) d;

        // this must have a body and the other may not
        if (!this.hasBodyText() || other.hasBodyText()) {
            return false;
        }

        if (!this.headerMatches(other)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(this.ctx), // s114
                    String.format(
                            "the header of %s %s in the package body does not match that in the package specification",
                            kind(), name));
        }

        // The body declaration replaces the specification item in the symbol table, so it takes
        // what it may leave to the specification. The default values of the specification are
        // constants (see jsp_eval_pkg_sp_arg_defaults () in jsp_cl.cpp), so they are the same in
        // the body.
        directive = other.directive;
        for (int i = 0; i < paramList.nodes.size(); i++) {
            DeclParam bp = paramList.nodes.get(i);
            DeclParam sp = other.paramList.nodes.get(i);
            if (!bp.hasDefault() && sp.hasDefault()) {
                ((DeclParamIn) bp).inheritDefault((DeclParamIn) sp);
            }
        }

        return true;
    }
}

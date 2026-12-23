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

package com.cubrid.plcsql.compiler;

import static com.cubrid.plcsql.compiler.antlrgen.PlcParser.*;
import static com.cubrid.plcsql.compiler.antlrgen.StaticSqlWithRecordsParser.*;

import com.cubrid.jsp.data.ColumnInfo;
import com.cubrid.jsp.data.CompileResponse;
import com.cubrid.jsp.data.DBType;
import com.cubrid.jsp.data.Dependency;
import com.cubrid.jsp.value.DateTimeParser;
import com.cubrid.jsp.value.NumericValue;
import com.cubrid.plcsql.compiler.antlrgen.PlcParser.Create_routineContext;
import com.cubrid.plcsql.compiler.antlrgen.PlcParserBaseVisitor;
import com.cubrid.plcsql.compiler.antlrgen.StaticSqlWithRecordsLexer;
import com.cubrid.plcsql.compiler.antlrgen.StaticSqlWithRecordsParser;
import com.cubrid.plcsql.compiler.ast.*;
import com.cubrid.plcsql.compiler.ast.loopOpt.*;
import com.cubrid.plcsql.compiler.error.*;
import com.cubrid.plcsql.compiler.serverapi.*;
import com.cubrid.plcsql.compiler.type.*;
import java.math.BigDecimal;
import java.math.BigInteger;
import java.time.LocalDate;
import java.time.LocalDateTime;
import java.time.LocalTime;
import java.time.ZonedDateTime;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.LinkedHashMap;
import java.util.LinkedList;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.Stack;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.antlr.v4.runtime.*;
import org.antlr.v4.runtime.tree.*;

// parse tree --> AST converter
public class ParseTreeConverter extends PlcParserBaseVisitor<AstNode> {

    public final SymbolStack symbolStack = new SymbolStack();
    public final Set<Dependency> dependencies = new HashSet<>();
    public NodeList<Decl> pkgSpecItems;
    public final String unitOwner;

    public ParseTreeConverter(
            InstanceStore iStore,
            String unitOwner,
            Set<String> referencedClasses,
            Set<String> referencedMethods,
            int lineOffset,
            List<String> correlationNames) {
        this.iStore = iStore;
        // the server sends the owner already unquoted and case-converted, so only the case has to
        // match
        this.unitOwner = unitOwner.toUpperCase(Locale.ROOT);
        this.referencedClasses = referencedClasses;
        this.referencedMethods = referencedMethods;
        this.lineOffset = lineOffset;
        for (String n : correlationNames) {
            this.correlationNames.add(Misc.getNormalizedText(n));
        }
        this.sqlSerialNo = 1;
    }

    public List<CompileResponse.CorrelationUse> getCorrelationUses() {
        return new ArrayList<>(correlationUses.values());
    }

    private void checkLabel(String name, ParserRuleContext labelCtx) {
        String label = Misc.getNormalizedText(labelCtx);
        if (!name.equals(label)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(labelCtx),
                    "label does not match the package name " + name);
        }
    }

    public UnitPkg convertPackageCode(ParseTree specTree, ParseTree bodyTree) {

        symbolStack.pushSymbolTable("package", Misc.RoutineType.PKG_INIT);

        Create_package_specContext specContext =
                ((Sql_scriptContext) specTree).create_package_spec();
        assert specContext != null;

        // check name and label
        String name = Misc.getNormalizedText(specContext.uniq_name().name);
        if (specContext.label_name() != null) {
            checkLabel(name, specContext.label_name()); // s105
        }
        unitName = name;

        if (specContext.authid_spec() != null && specContext.authid_spec().authid_caller() != null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(specContext.authid_spec()), // s448
                    "invoker's rights (AUTHID CALLER or AUTHID CURRENT_USER) are not supported yet");
        }

        // The package initialization (the initial values of the package variables/constants and
        // the package initializer) runs when the package class is used first, which can be in a
        // call to a PARALLEL_ENABLE function, where the server-side SQL is forbidden. So, if the
        // spec has a PARALLEL_ENABLE function, the initialization follows the same restrictions.
        isPkgInitUnderParallelEnable = false;
        if (specContext.seq_of_declare_specs() != null) {
            for (Declare_specContext ds : specContext.seq_of_declare_specs().declare_spec()) {
                Routine_declContext rd = ds.routine_decl();
                if (rd != null && !rd.routine_header().parallel_enable_spec().isEmpty()) {
                    isPkgInitUnderParallelEnable = true;
                    break;
                }
            }
        }

        // visit package spec items
        topLevelStmt = CREATE_PKG_SPEC;
        pkgSpecItems = visitSeq_of_declare_specs(specContext.seq_of_declare_specs());
        for (Decl d : pkgSpecItems.nodes) {
            d.setPkgItem();
            d.setPkgPublic();
        }

        String comment = null;
        if (specContext.CHAR_STRING() != null) {
            comment = Misc.peelCharString(specContext.CHAR_STRING().getText());
        }

        Body initializer = null;
        StmtLoop.LoopOptimizables pkgInitLoopOptimizables = null;
        Set<SqlUse> pkgInitSqlUses = null;
        NodeList<Decl> pkgBodyItems = null;
        if (bodyTree == null) {
            symbolStack.getCurrentScope().setDeclDone();
        } else {

            Create_package_bodyContext bodyContext =
                    ((Sql_scriptContext) bodyTree).create_package_body();
            assert bodyContext != null;
            // one of declarations and body can be null, but not both by syntax.
            assert bodyContext.seq_of_declare_specs() != null || bodyContext.body() != null;

            // check name and label
            String nameInBody = Misc.getNormalizedText(bodyContext.uniq_name().name);
            assert name.equals(nameInBody) : (name + " != " + nameInBody);
            if (bodyContext.label_name() != null) {
                checkLabel(name, bodyContext.label_name()); // s106
            }

            // visit package body items
            topLevelStmt = CREATE_PKG_BODY;
            if (bodyContext.seq_of_declare_specs() == null) {
                symbolStack.getCurrentScope().setDeclDone();
            } else {
                pkgBodyItems = visitSeq_of_declare_specs(bodyContext.seq_of_declare_specs());
                for (Decl d : pkgBodyItems.nodes) {
                    d.setPkgItem();
                }
            }

            if (bodyContext.body() != null) {
                enterPkgInit();

                // the package initializer is treated as a top level routine in the loop
                // optimization: see previsitRoutine_decl() and visitRoutine_decl()
                pkgInitLoopOptimizables = new StmtLoop.LoopOptimizables();
                pkgInitSqlUses = new HashSet<>();
                routineLoopOptimizablesStack.push(pkgInitLoopOptimizables);
                sqlUsesOfTopLevelRoutine = pkgInitSqlUses;
                routineDefNestLevel++;
                try {
                    initializer = visitBody(bodyContext.body());
                } finally {
                    routineDefNestLevel--;
                    sqlUsesOfTopLevelRoutine = null;
                    routineLoopOptimizablesStack.pop();
                    exitPkgInit();
                }
                if (bodyContext.body().label_name() != null) {
                    checkLabel(name, bodyContext.body().label_name()); // s096
                }
            }
        }

        symbolStack.popSymbolTable();

        // every other stacks must have been popped except for PREDEFINED and MAIN (level 0 and 1)
        assert symbolStack.getSize() == 2;
        assert EMPTY_PARAMS.nodes.size() == 0;
        assert EMPTY_ARGS.nodes.size() == 0;

        NodeList<Decl> pkgItems = new NodeList<>();
        pkgItems.nodes.addAll(pkgSpecItems.nodes);
        if (pkgBodyItems != null) {
            pkgItems.nodes.addAll(pkgBodyItems.nodes);
        }

        DeclPackage declPkg =
                new DeclPackage(
                        specContext,
                        name,
                        comment,
                        pkgItems,
                        initializer,
                        pkgInitLoopOptimizables,
                        pkgInitSqlUses);
        // package is not put into the symbol table because it is never referenced in its own
        // definition,
        // but its scope must be set as other declarations
        declPkg.setScope(symbolStack.getCurrentScope());

        // connectionRequired can be updated in askServerSemanticQuestions()
        askServerSemanticQuestions();

        return new UnitPkg(specContext, connectionRequired, unitOwner, declPkg);
    }

    public void askServerSemanticQuestions() {
        if (semanticQuestions.size() == 0) {
            return; // nothing to do
        }

        List<ServerAPI.Question> questions = new ArrayList(semanticQuestions.values());
        List<ServerAPI.Question> answered =
                ServerAPI.getGlobalSemantics(questions); // this may take a long time

        int seqNo = -1;
        Iterator<AstNode> iterNodes = semanticQuestions.keySet().iterator();
        for (ServerAPI.Question q : answered) {

            assert q.seqNo >= 0;

            AstNode node = null;
            while (true) {
                node = iterNodes.next();
                assert node != null;
                seqNo++;
                if (seqNo == q.seqNo) {
                    break;
                }
            }

            if (q.errCode != 0) {
                throw new SemanticError(Misc.getLineColumnOf(node.ctx), q.errMsg); // s411
            }

            if (q instanceof ServerAPI.ProcedureSignature) {
                ServerAPI.ProcedureSignature ps = (ServerAPI.ProcedureSignature) q;

                NodeList<DeclParam> paramList = new NodeList<>();
                String err = makeParamList(paramList, ps.name, ps.params);
                if (err != null) {
                    throw new SemanticError( // s412
                            Misc.getLineColumnOf(node.ctx), err);
                }

                assert node instanceof StmtGlobalProcCall;
                StmtGlobalProcCall gpc = (StmtGlobalProcCall) node;
                assert gpc.name.equals(ps.name);

                int errCode = checkArguments(gpc.args, paramList);
                if (errCode < 0) {
                    throw new SemanticError( // s413
                            Misc.getLineColumnOf(node.ctx),
                            "the number of arguments to procedure "
                                    + ps.name
                                    + " does not match the number of the procedure's formal parameters");
                } else if (errCode > 0) {
                    throw new SemanticError( // s414
                            Misc.getLineColumnOf(node.ctx),
                            "argument "
                                    + errCode
                                    + " to the call of "
                                    + ps.name
                                    + " must be updatable because it is to an OUT parameter");
                }

                gpc.decl =
                        new DeclProc(
                                null, ps.name, null, null, null, true, paramList, ps.directive);

                gpc.usesDefaultArg = (gpc.args.nodes.size() < paramList.nodes.size());
                gpc.targetClass = ps.targetClass;
                gpc.uniqueName = ps.uniqueName;
                rejectIfParallelRestricted(gpc);
                if (Misc.isEmptyStr(ps.targetClass) || gpc.usesDefaultArg) {
                    connectionRequired = true;
                } else {
                    // PL/CSQL SP call without using default arguments
                    referencedClasses.add(ps.targetClass);
                    referencedMethods.add(Misc.methodKey(ps.targetClass, ps.uniqueName));
                }

            } else if (q instanceof ServerAPI.FunctionSignature) {
                ServerAPI.FunctionSignature fs = (ServerAPI.FunctionSignature) q;

                NodeList<DeclParam> paramList = new NodeList<>();
                String err = makeParamList(paramList, fs.name, fs.params);
                if (err != null) {
                    throw new SemanticError( // s415
                            Misc.getLineColumnOf(node.ctx), err);
                }

                assert node instanceof ExprGlobalFuncCall;
                ExprGlobalFuncCall gfc = (ExprGlobalFuncCall) node;
                assert gfc.name.equals(fs.name);

                int errCode = checkArguments(gfc.args, paramList);
                if (errCode < 0) {
                    throw new SemanticError( // s416
                            Misc.getLineColumnOf(node.ctx),
                            "the number of arguments to function "
                                    + fs.name
                                    + " does not match the number of the function's formal parameters");
                } else if (errCode > 0) {
                    throw new SemanticError( // s417
                            Misc.getLineColumnOf(node.ctx),
                            "argument "
                                    + errCode
                                    + " to the call of "
                                    + fs.name
                                    + " must be updatable because it is to an OUT parameter");
                }

                if (fs.retType.type == com.cubrid.jsp.data.DBType.DB_RESULTSET) {
                    throw new SemanticError( // s438
                            Misc.getLineColumnOf(node.ctx),
                            "a function that returns a query result set cannot be called from PL/CSQL."
                                    + " Use JDBC CallableStatement to call it");
                }

                if (!DBTypeAdapter.isSupported(fs.retType.type)) {
                    String sqlType = DBTypeAdapter.getSqlTypeName(fs.retType.type);
                    throw new SemanticError( // s418
                            Misc.getLineColumnOf(node.ctx),
                            "the function uses unsupported type "
                                    + sqlType
                                    + " as its return type");
                }

                Type retType = DBTypeAdapter.getValueType(iStore, fs.retType.type);

                gfc.decl =
                        new DeclFunc(
                                null,
                                fs.name,
                                null,
                                null,
                                null,
                                true,
                                paramList,
                                fs.directive,
                                TypeSpec.getBogus(iStore, retType));

                gfc.usesDefaultArg = (gfc.args.nodes.size() < paramList.nodes.size());
                gfc.targetClass = fs.targetClass;
                gfc.uniqueName = fs.uniqueName;
                rejectIfParallelRestricted(gfc);
                if (Misc.isEmptyStr(fs.targetClass) || gfc.usesDefaultArg) {
                    connectionRequired = true;
                } else {
                    // PL/CSQL SP call without using default arguments
                    referencedClasses.add(fs.targetClass);
                    referencedMethods.add(Misc.methodKey(fs.targetClass, fs.uniqueName));
                }

            } else if (q instanceof ServerAPI.SerialOrNot) {

                assert node instanceof ExprSerialVal;
                ((ExprSerialVal) node).verified = true;
            } else {
                assert false : "unreachable";
            }
        }
    }

    @Override
    public UnitSp visitSql_script(Sql_scriptContext ctx) {

        UnitSp ret = null;

        // only create procedure/function reaches here.
        // create packge (body) does not reach here, but reach convertPackageCode
        assert ctx.create_routine() != null;

        topLevelStmt = CREATE_SP;
        DeclRoutine decl = visitCreate_routine(ctx.create_routine());

        // connectionRequired can be updated in askServerSemanticQuestions()
        askServerSemanticQuestions();

        ret = new UnitSp(ctx, connectionRequired, unitOwner, decl);

        // every other stacks must have been popped except for PREDEFINED and MAIN (level 0 and 1)
        assert symbolStack.getSize() == 2;
        assert EMPTY_PARAMS.nodes.size() == 0;
        assert EMPTY_ARGS.nodes.size() == 0;

        return ret;
    }

    @Override
    public DeclRoutine visitCreate_routine(Create_routineContext ctx) {

        if (ctx.routine_decl().body() == null) {
            // syntax allows this for the routine forward decl in a package. but
            // it is an error in CREATE PROCEDURE/FUNCTION statements
            String kind =
                    ctx.routine_decl().routine_header().PROCEDURE() != null
                            ? "PROCEDURE"
                            : "FUNCTION";
            throw new SemanticError( // s109
                    Misc.getLineColumnOf(ctx),
                    "CREATE " + kind + " must have a body of statements");
        }

        previsitRoutine_decl(ctx.routine_decl());
        return visitRoutine_decl(ctx.routine_decl());
    }

    @Override
    public DeclPackage visitCreate_package_spec(Create_package_specContext ctx) {
        assert false; // unreachable. see convertPackageCode
        return null;
    }

    @Override
    public DeclPackage visitCreate_package_body(Create_package_bodyContext ctx) {
        assert false; // unreachable. see convertPackageCode
        return null;
    }

    @Override
    public NodeList<DeclParam> visitParameter_list(Parameter_listContext ctx) {

        if (ctx == null) {
            return EMPTY_PARAMS;
        }

        NodeList<DeclParam> ret = new NodeList<>();

        if (previsiting) {

            for (ParameterContext pc : ctx.parameter()) {
                DeclParam dp = (DeclParam) visit(pc);
                ret.addNode(dp);
            }
        } else {

            int DECL_TOP_LEVEL = SymbolStack.LEVEL_MAIN + (topLevelStmt == CREATE_SP ? 0 : 1);
            boolean ofTopLevel = (symbolStack.getCurrentScope().level == DECL_TOP_LEVEL + 1);
            boolean paramDefaultFound = false;

            for (ParameterContext pc : ctx.parameter()) {
                DeclParam dp = (DeclParam) visit(pc);

                if (dp.hasDefault()) {
                    paramDefaultFound = true;
                } else {
                    if (paramDefaultFound) {
                        throw new SemanticError(
                                Misc.getLineColumnOf(pc), // s095
                                "parameter "
                                        + dp.name
                                        + " must have a default value because its predecessor has one");
                    }
                }

                if (!ofTopLevel) {
                    if (dp.comment != null) {
                        throw new SemanticError(
                                Misc.getLineColumnOf(pc), // s108
                                "parameter "
                                        + dp.name
                                        + " cannot have a comment because it is of a local routine");
                    }
                }

                ret.addNode(dp);
            }
        }

        return ret;
    }

    @Override
    public NodeList<DeclParamIn> visitCursor_parameter_list(Cursor_parameter_listContext ctx) {

        if (ctx == null) {
            return EMPTY_CURSOR_PARAMS;
        }

        NodeList<DeclParamIn> ret = new NodeList<>();
        for (Cursor_parameterContext pc : ctx.cursor_parameter()) {
            ret.addNode(visitCursor_parameter(pc));
        }

        return ret;
    }

    @Override
    public DeclParamIn visitCursor_parameter(Cursor_parameterContext ctx) {
        String name = Misc.getNormalizedText(ctx.parameter_name());
        TypeSpec typeSpec;
        try {
            typeVisitMode = TYPE_VISIT_PARAM_IN;
            typeSpec = (TypeSpec) visit(ctx.type_spec());
        } finally {
            typeVisitMode = TYPE_VISIT_NORMAL;
        }

        DeclParamIn ret = new DeclParamIn(ctx, name, null, typeSpec, false, null);
        symbolStack.putDecl(name, ret);

        return ret;
    }

    @Override
    public DeclParamIn visitParameter_in(Parameter_inContext ctx) {
        String name = Misc.getNormalizedText(ctx.parameter_name());
        TypeSpec typeSpec;
        try {
            typeVisitMode = TYPE_VISIT_PARAM_IN;
            typeSpec = (TypeSpec) visit(ctx.type_spec());
        } finally {
            typeVisitMode = TYPE_VISIT_NORMAL;
        }

        // the default value is visited in the visit, not in the previsit, so that it can use the
        // routines declared after this routine in the same declaration block. The previsit only
        // records whether there is one, for the calls of this routine visited in between
        boolean hasDefault = ctx.default_value_part() != null;
        Expr defaultVal = previsiting ? null : visitExpression(ctx.default_value_part());

        String comment = null;
        if (ctx.COMMENT() != null) {
            comment = Misc.peelCharString(ctx.CHAR_STRING().getText());
        }

        DeclParamIn ret = new DeclParamIn(ctx, name, comment, typeSpec, hasDefault, defaultVal);
        symbolStack.putDecl(name, ret);

        return ret;
    }

    @Override
    public DeclParamOut visitParameter_out(Parameter_outContext ctx) {
        String name = Misc.getNormalizedText(ctx.parameter_name());
        TypeSpec typeSpec;
        try {
            typeVisitMode = TYPE_VISIT_PARAM_OUT;
            typeSpec = (TypeSpec) visit(ctx.type_spec());
        } finally {
            typeVisitMode = TYPE_VISIT_NORMAL;
        }

        boolean alsoIn = ctx.IN() != null || ctx.INOUT() != null;

        String comment = null;
        if (ctx.COMMENT() != null) {
            comment = Misc.peelCharString(ctx.CHAR_STRING().getText());
        }

        DeclParamOut ret = new DeclParamOut(ctx, name, comment, typeSpec, alsoIn);
        symbolStack.putDecl(name, ret);

        return ret;
    }

    @Override
    public TypeSpec visitPercent_type(Percent_typeContext ctx) {

        if (ctx.qualified_id() == null) {

            // case <variable>%TYPE
            ExprId id = visitNonFuncIdentifier(ctx.identifier()); // s000: undeclared id
            if (!(id.decl instanceof DeclIdTypeDeclared)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s001
                        id.name
                                + " may not use %TYPE because it is neither a parameter of a "
                                + "procedure/function, variable, nor constant");
            }

            return new TypeSpecPercentId(ctx, id.name, ((DeclIdTypeDeclared) id.decl).typeSpec());
        } else {

            // case <X>%TYPE where X is one of
            //  . (<owner>.)<table>.<column>
            //  . (<owner>.)<pkg>.<var>
            //  . (<owner>.)<pkg>.<const>
            String qualifiedId = Misc.getNormalizedText(ctx.qualified_id(), false);
            assert (qualifiedId.indexOf(".") >= 0); // by syntax
            String[] split = qualifiedId.split("\\.");

            String qualifier, name;
            switch (split.length) {
                case 2:
                    qualifier = split[0];
                    name = split[1];
                    break;
                case 3:
                    qualifier = split[0] + "." + split[1];
                    name = split[2];
                    break;
                default:
                    assert false; // by syntax
                    qualifier = null;
                    name = null;
            }

            TypeSpecPercent ret = new TypeSpecPercent(ctx, qualifier, name, typeVisitMode);
            resolveTypeSpecPercent(ret, qualifier, name);
            return ret;
        }
    }

    // ask the server the type of <qualifier>.<name> at once, as %ROWTYPE does,
    // so that the type can be used in the parse tree conversion (e.g. OPEN-FOR of SYS_REFCURSOR)
    private void resolveTypeSpecPercent(TypeSpecPercent tsp, String qualifier, String name) {

        List<ServerAPI.Question> answered =
                ServerAPI.getGlobalSemantics(Arrays.asList(new ServerAPI.IdType(qualifier, name)));
        if (answered == null) {
            throw new RuntimeException(
                    "internal error: failed to get the type of " + qualifier + "." + name);
        }
        assert answered.size() == 1;

        ServerAPI.IdType it = (ServerAPI.IdType) answered.get(0);
        if (it.errCode != 0) {
            throw new SemanticError(Misc.getLineColumnOf(tsp.ctx), it.errMsg); // s411
        }
        tsp.qidKind = it.qidKind;

        // package variables and constants of PL-only types
        if (it.typeInfo.dbType == DBType.DB_PL_BOOLEAN) {
            tsp.type = Type.BOOLEAN;
            return;
        } else if (it.typeInfo.dbType == DBType.DB_PL_SYS_REFCURSOR) {
            tsp.type = Type.SYS_REFCURSOR;
            return;
        } else if (it.typeInfo.dbType == DBType.DB_PL_RECORD) {
            throw new SemanticError( // s440
                    Misc.getLineColumnOf(tsp.ctx),
                    tsp.qualifier + "." + tsp.id + " of a record type cannot be used with %TYPE");
        }

        if (!DBTypeAdapter.isSupported(it.typeInfo.dbType)) {
            String sqlType = DBTypeAdapter.getSqlTypeName(it.typeInfo.dbType);
            throw new SemanticError( // s410
                    Misc.getLineColumnOf(tsp.ctx),
                    tsp.qualifier + "." + tsp.id + " has an unsupported type " + sqlType);
        }

        if (tsp.typeVisitMode == TYPE_VISIT_NORMAL
                || (it.typeInfo.dbType == DBType.DB_NUMERIC
                        && (tsp.typeVisitMode == TYPE_VISIT_PARAM_OUT
                                || tsp.typeVisitMode == TYPE_VISIT_RETURN))) {
            tsp.type =
                    DBTypeAdapter.getDeclType(
                            iStore, it.typeInfo.dbType, it.typeInfo.prec, it.typeInfo.scale);
        } else {
            // Visiting a parameter type or return type.
            // Ignore specified precision and scale.
            tsp.type = DBTypeAdapter.getValueType(iStore, it.typeInfo.dbType);
        }
    }

    @Override
    public TypeSpec visitPercent_rowtype(Percent_rowtypeContext ctx) {

        String row;

        if (ctx.qualified_id() == null) {
            ExprId id;
            try {
                // first, check the case in which the identifier is a cursor.
                id = visitNonFuncIdentifier(ctx.identifier());
                if (id.decl instanceof DeclCursor) {
                    return new TypeSpec(ctx, ((DeclCursor) id.decl).recordTypeSpec.type);
                } else {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s076
                            "%ROWTYPE cannot be applied to a non-cursor variable " + id.name);
                }
            } catch (UndeclaredId e) {
                // OK: 'row' is not a cursor, and can be a table
                row = Misc.getNormalizedText(ctx.identifier());
            }
        } else {
            // row can be one of owner.table, (TODO and (owner.)pkg.cursor)
            row = Misc.getNormalizedText(ctx.qualified_id(), false);
        }

        List<SqlSemantics> answer =
                ServerAPI.getSqlSemantics(Arrays.asList("select * from " + row));
        if (answer == null) {
            throw new RuntimeException("internal error: failed to get the semantics of " + row);
        }
        assert answer.size() == 1;

        SqlSemantics sws = answer.get(0);
        if (sws.errCode != 0) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s077
                    row + " is neither a table nor a cursor");
        }

        // row is a table
        dependencies.add(new Dependency(Dependency.OBJ_TYPE_TABLE, row, unitOwner));

        StaticSql staticSql = checkAndConvertStaticSql(false, sws, ctx);
        List<Misc.Pair<String, Type>> selectList = staticSql.selectList;
        assert selectList != null;
        if (selectList.size() == 0) {
            throw new RuntimeException(row + " has no columns"); // unlikely ...
        }

        return new TypeSpec(ctx, TypeRecord.getInstance(iStore, row, selectList));
    }

    @Override
    public TypeSpec visitNumeric_type(Numeric_typeContext ctx) {

        if (typeVisitMode != TYPE_VISIT_NORMAL) {
            if (ctx.precision != null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s091
                        "precision may not be specified in parameter types and return types");
            }

            return new TypeSpec(ctx, Type.NUMERIC_ANY);
        }

        int precision = NumericValue.DB_DEFAULT_NUMERIC_PRECISION; // default
        short scale = NumericValue.DB_DEFAULT_NUMERIC_SCALE; // default

        try {
            if (ctx.precision != null) {
                precision = Integer.parseInt(ctx.precision.getText());
                if (precision < NumericValue.DB_MIN_NUMERIC_PRECISION
                        || precision > NumericValue.DB_MAX_FIXED_NUMERIC_PRECISION) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s067
                            "precision must be one of the integers "
                                    + NumericValue.DB_MIN_NUMERIC_PRECISION
                                    + " to "
                                    + NumericValue.DB_MAX_FIXED_NUMERIC_PRECISION);
                }

                if (ctx.scale != null) {
                    scale = Short.parseShort(ctx.scale.getText());
                    if (scale < NumericValue.DB_MIN_FIXED_NUMERIC_SCALE
                            || scale > NumericValue.DB_MAX_FIXED_NUMERIC_SCALE) {
                        throw new SemanticError(
                                Misc.getLineColumnOf(ctx), // s054
                                "scale must be one of the integers "
                                        + NumericValue.DB_MIN_FIXED_NUMERIC_SCALE
                                        + " to "
                                        + NumericValue.DB_MAX_FIXED_NUMERIC_SCALE);
                    }
                }
            }
        } catch (NumberFormatException e) {
            assert false; // by syntax
            throw new RuntimeException("unreachable");
        }

        return new TypeSpec(ctx, TypeNumeric.getInstance(iStore, precision, scale));
    }

    @Override
    public TypeSpec visitChar_type(Char_typeContext ctx) {

        if (typeVisitMode != TYPE_VISIT_NORMAL) {
            if (ctx.length != null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s092
                        "length may not be specified in parameter types and return types");
            }

            return new TypeSpec(ctx, Type.STRING_ANY);
        }

        int length = TypeChar.DEFAULT_LEN; // default

        try {
            if (ctx.length != null) {
                length = Integer.parseInt(ctx.length.getText());
                if (length < 1 || length > TypeChar.MAX_LEN) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s069
                            "length must be one of the integers 1 to " + TypeChar.MAX_LEN);
                }
            }
        } catch (NumberFormatException e) {
            assert false; // by syntax
            throw new RuntimeException("unreachable");
        }

        return new TypeSpec(ctx, TypeChar.getInstance(iStore, length));
    }

    @Override
    public TypeSpec visitVarchar_type(Varchar_typeContext ctx) {

        if (typeVisitMode != TYPE_VISIT_NORMAL) {
            if (ctx.length != null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s093
                        "length may not be specified in parameter types and return types");
            }

            return new TypeSpec(ctx, Type.STRING_ANY);
        }

        int length = TypeVarchar.DEFAULT_LEN; // default

        try {
            if (ctx.length != null) {
                length = Integer.parseInt(ctx.length.getText());
                if (length < 1 || length > TypeVarchar.MAX_LEN) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s070
                            "length must be one of the integers 1 to " + TypeVarchar.MAX_LEN);
                }
            }
        } catch (NumberFormatException e) {
            assert false; // by syntax
            throw new RuntimeException("unreachable");
        }

        return new TypeSpec(ctx, TypeVarchar.getInstance(iStore, length));
    }

    @Override
    public TypeSpec visitSimple_type(Simple_typeContext ctx) {
        String plcType = Misc.getNormalizedText(ctx);
        Type ty = nameToType.get(plcType);
        assert ty != null;
        return new TypeSpec(ctx, ty);
    }

    @Override
    public Expr visitDefault_value_part(Default_value_partContext ctx) {
        if (ctx == null) {
            return null;
        }
        return visitExpression(ctx.expression());
    }

    @Override
    public Expr visitAnd_exp(And_expContext ctx) {
        Expr l = visitExpression(ctx.expression(0));
        Expr r = visitExpression(ctx.expression(1));

        return new ExprBinaryOp(ctx, "And", l, r);
    }

    @Override
    public Expr visitOr_exp(Or_expContext ctx) {
        Expr l = visitExpression(ctx.expression(0));
        Expr r = visitExpression(ctx.expression(1));

        return new ExprBinaryOp(ctx, "Or", l, r);
    }

    @Override
    public Expr visitXor_exp(Xor_expContext ctx) {
        Expr l = visitExpression(ctx.expression(0));
        Expr r = visitExpression(ctx.expression(1));

        return new ExprBinaryOp(ctx, "Xor", l, r);
    }

    @Override
    public Expr visitNot_exp(Not_expContext ctx) {
        Expr o = visitExpression(ctx.unary_logical_expression());
        return new ExprUnaryOp(ctx, "Not", o);
    }

    @Override
    public Expr visitRel_exp(Rel_expContext ctx) {
        String opStr = null;

        Relational_operatorContext op = ctx.relational_operator();
        if (op.EQUALS_OP() != null) {
            opStr = "Eq";
        } else if (op.NULL_SAFE_EQUALS_OP() != null) {
            opStr = "NullSafeEq";
        } else if (op.NOT_EQUAL_OP() != null) {
            opStr = "Neq";
        } else if (op.LE() != null) {
            opStr = "Le";
        } else if (op.GE() != null) {
            opStr = "Ge";
        } else if (op.LT() != null) {
            opStr = "Lt";
        } else if (op.GT() != null) {
            opStr = "Gt";
        }
        if (opStr == null) {
            assert false : "unreachable"; // by syntax
            throw new RuntimeException("unreachable");
        }

        Expr l = visitExpression(ctx.relational_expression(0));
        Expr r = visitExpression(ctx.relational_expression(1));

        return new ExprBinaryOp(ctx, opStr, l, r);
    }

    @Override
    public Expr visitIs_null_exp(Is_null_expContext ctx) {
        Expr o = visitExpression(ctx.is_null_expression());

        Expr expr = new ExprUnaryOp(ctx, "IsNull", o);
        return ctx.NOT() == null ? expr : new ExprUnaryOp(ctx, "Not", expr);
    }

    @Override
    public Expr visitBetween_exp(Between_expContext ctx) {
        Expr target = visitExpression(ctx.between_expression());
        Expr lowerBound = visitExpression(ctx.between_elements().between_expression(0));
        Expr upperBound = visitExpression(ctx.between_elements().between_expression(1));

        Expr expr = new ExprBetween(ctx, target, lowerBound, upperBound);
        return ctx.NOT() == null ? expr : new ExprUnaryOp(ctx, "Not", expr);
    }

    @Override
    public Expr visitIn_exp(In_expContext ctx) {
        Expr target = visitExpression(ctx.in_expression());
        NodeList<Expr> inElements = visitIn_elements(ctx.in_elements());

        Expr expr = new ExprIn(ctx, target, inElements);
        return ctx.NOT() == null ? expr : new ExprUnaryOp(ctx, "Not", expr);
    }

    @Override
    public NodeList<Expr> visitIn_elements(In_elementsContext ctx) {

        NodeList<Expr> ret = new NodeList<>();

        for (In_expressionContext e : ctx.in_expression()) {
            ret.addNode(visitExpression(e));
        }

        return ret;
    }

    @Override
    public Expr visitLike_exp(Like_expContext ctx) {

        Expr target = visitExpression(ctx.like_expression());
        Expr pattern = visitExpression(ctx.pattern);
        ExprStr escape = ctx.escape == null ? null : visitQuoted_string(ctx.escape);

        if (escape != null) {
            String escapeStr = escape.val;
            if (escapeStr.length() != 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.escape), // s002
                        "the escape does not consist of a single character");
            }
        }

        Expr expr = new ExprLike(ctx, target, pattern, escape);
        return ctx.NOT() == null ? expr : new ExprUnaryOp(ctx, "Not", expr);
    }

    @Override
    public Expr visitMult_exp(Mult_expContext ctx) {
        Expr l = visitExpression(ctx.concatenation(0));
        Expr r = visitExpression(ctx.concatenation(1));
        String opStr =
                ctx.ASTERISK() != null
                        ? "Mult"
                        : ctx.SOLIDUS() != null
                                ? "Div"
                                : ctx.DIV() != null ? "DivInt" : ctx.MOD() != null ? "Mod" : null;
        if (opStr == null) {
            assert false : "unreachable"; // by syntax
            throw new RuntimeException("unreachable");
        }

        return new ExprBinaryOp(ctx, opStr, l, r);
    }

    @Override
    public Expr visitAdd_exp(Add_expContext ctx) {

        Expr l = visitExpression(ctx.concatenation(0));
        Expr r = visitExpression(ctx.concatenation(1));

        String opStr = ctx.PLUS_SIGN() != null ? "Add" : "Subtract";
        return new ExprBinaryOp(ctx, opStr, l, r);
    }

    @Override
    public Expr visitStr_concat_exp(Str_concat_expContext ctx) {

        Expr l = visitExpression(ctx.concatenation(0));
        Expr r = visitExpression(ctx.concatenation(1));

        return new ExprBinaryOp(ctx, "Concat", l, r);
    }

    @Override
    public Expr visitSign_exp(Sign_expContext ctx) {
        Expr o = visitExpression(ctx.unary_expression());

        Expr ret =
                ctx.PLUS_SIGN() != null
                        ? o
                        : ctx.MINUS_SIGN() != null ? new ExprUnaryOp(ctx, "Neg", o) : null;
        if (ret == null) {
            assert false : "unreachable"; // by syntax
            throw new RuntimeException("unreachable");
        }

        return ret;
    }

    @Override
    public Expr visitBit_compli_exp(Bit_compli_expContext ctx) {
        Expr o = visitExpression(ctx.unary_expression());
        return new ExprUnaryOp(ctx, "BitCompli", o);
    }

    @Override
    public Expr visitBit_shift_exp(Bit_shift_expContext ctx) {
        Expr l = visitExpression(ctx.concatenation(0));
        Expr r = visitExpression(ctx.concatenation(1));
        String opStr =
                ctx.LT2() != null ? "BitShiftLeft" : ctx.GT2() != null ? "BitShiftRight" : null;
        if (opStr == null) {
            assert false : "unreachable"; // by syntax
            throw new RuntimeException("unreachable");
        }

        return new ExprBinaryOp(ctx, opStr, l, r);
    }

    @Override
    public Expr visitBit_and_exp(Bit_and_expContext ctx) {
        Expr l = visitExpression(ctx.concatenation(0));
        Expr r = visitExpression(ctx.concatenation(1));
        return new ExprBinaryOp(ctx, "BitAnd", l, r);
    }

    @Override
    public Expr visitBit_xor_exp(Bit_xor_expContext ctx) {
        Expr l = visitExpression(ctx.concatenation(0));
        Expr r = visitExpression(ctx.concatenation(1));
        return new ExprBinaryOp(ctx, "BitXor", l, r);
    }

    @Override
    public Expr visitBit_or_exp(Bit_or_expContext ctx) {
        Expr l = visitExpression(ctx.concatenation(0));
        Expr r = visitExpression(ctx.concatenation(1));
        return new ExprBinaryOp(ctx, "BitOr", l, r);
    }

    @Override
    public ExprDate visitDate_exp(Date_expContext ctx) {

        String s = ctx.quoted_string().getText();
        s = unquoteStr(s);
        LocalDate date = DateTimeParser.DateLiteral.parse(s);
        if (date == null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s003
                    "invalid DATE string: " + s);
        }
        // System.out.println("[temp] date=" + date);
        return new ExprDate(ctx, date);
    }

    @Override
    public ExprTime visitTime_exp(Time_expContext ctx) {

        String s = ctx.quoted_string().getText();
        s = unquoteStr(s);
        LocalTime time = DateTimeParser.TimeLiteral.parse(s);
        if (time == null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s004
                    "invalid TIME string: " + s);
        }
        // System.out.println("[temp] time=" + time);
        return new ExprTime(ctx, time);
    }

    @Override
    public ExprTimestamp visitTimestamp_exp(Timestamp_expContext ctx) {

        String s = ctx.quoted_string().getText();
        s = unquoteStr(s);
        ZonedDateTime timestamp = DateTimeParser.TimestampLiteral.parse(s);
        if (timestamp == null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s052
                    String.format("invalid TIMESTAMP string: %s", s));
        }
        return new ExprTimestamp(ctx, s);
    }

    @Override
    public ExprDatetime visitDatetime_exp(Datetime_expContext ctx) {

        String s = ctx.quoted_string().getText();
        s = unquoteStr(s);
        LocalDateTime datetime = DateTimeParser.DatetimeLiteral.parse(s);
        if (datetime == null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s005
                    "invalid DATETIME string: " + s);
        }
        // System.out.println("[temp] datetime=" + datetime);
        return new ExprDatetime(ctx, datetime);
    }

    @Override
    public ExprUint visitUint_exp(Uint_expContext ctx) {

        try {
            Type ty;
            BigDecimal bd = null;

            BigInteger bi = new BigInteger(ctx.UNSIGNED_INTEGER().getText());
            if (bi.compareTo(BIGINT_MAX) > 0 || bi.compareTo(BIGINT_MIN) < 0) {
                bd = new BigDecimal(ctx.UNSIGNED_INTEGER().getText());
                assert bd.scale() == 0;

                bd = NumericValue.adjustPrecisionScale(bd);
                if (bd == null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s006
                            "Invalid NUMERIC literal: data overflow on data type numeric");
                }
                ty = Type.NUMERIC_ANY;
            } else if (bi.compareTo(INT_MAX) > 0 || bi.compareTo(INT_MIN) < 0) {
                ty = Type.BIGINT;
            } else {
                ty = Type.INT;
            }

            if (ty == Type.NUMERIC_ANY) {
                return new ExprUint(ctx, bd.toPlainString(), ty);
            } else {
                return new ExprUint(ctx, bi.toString(), ty);
            }
        } catch (NumberFormatException e) {
            assert false : "unreachable"; // by syntax
            throw new RuntimeException("unreachable");
        }
    }

    @Override
    public ExprFloat visitFp_num_exp(Fp_num_expContext ctx) {
        try {

            String text = ctx.FLOATING_POINT_NUM().getText().toLowerCase(Locale.ROOT);

            if (text.indexOf("e") >= 0) {
                // double type
                Double d = new Double(text);
                return new ExprFloat(ctx, text, Type.DOUBLE);
            } else if (text.endsWith("f")) {
                // float type
                Float f = new Float(text);
                return new ExprFloat(ctx, text, Type.FLOAT);
            } else {
                // numeric type
                if (text.endsWith(".")) {
                    text = text + "0";
                }
                BigDecimal bd = new BigDecimal(text);
                bd = NumericValue.adjustPrecisionScale(bd);
                if (bd == null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s057
                            "Invalid NUMERIC literal: data overflow on data type numeric");
                }
                return new ExprFloat(ctx, bd.toPlainString(), Type.NUMERIC_ANY);
            }

        } catch (NumberFormatException e) {
            throw new RuntimeException("unreachable");
        }
    }

    @Override
    public ExprStr visitQuoted_string(Quoted_stringContext ctx) {
        String val = ctx.getText();
        return new ExprStr(ctx, unquoteStr(val));
    }

    @Override
    public Expr visitNull_exp(Null_expContext ctx) {
        return new ExprNull(ctx);
    }

    @Override
    public Expr visitTrue_exp(True_expContext ctx) {
        return new ExprTrue(ctx);
    }

    @Override
    public Expr visitFalse_exp(False_expContext ctx) {
        return new ExprFalse(ctx);
    }

    private int getTargetScopeLevel(Qualified_idContext qualifiedId, String name) {

        if (topLevelStmt == CREATE_SP) {
            if (qualifiedId.qualSingle != null) {

                String qual = Misc.getNormalizedText(qualifiedId.qualSingle);
                if (qual.equals(unitOwner) && name.equals(unitName)) {

                    // OK: this is a recursive call to the stored procedure/function being defined
                    // Note that the owner name is not used afterwards.
                    return SymbolStack.LEVEL_MAIN;
                }
            }
        } else {
            // CREATE_PKG_SPEC or CREATE_PKG_BODY

            if (qualifiedId.qualSingle != null) {

                String qual = Misc.getNormalizedText(qualifiedId.qualSingle);
                if (qual.equals(unitName)
                        && symbolStack.isDeclaredAt(name, SymbolStack.LEVEL_MAIN + 1)) {

                    // OK: this is a call to a procedure/function in the package being defined.
                    // If the package has no member of the name, the name is the routine of the user
                    // named so, as in SQL (see jsp_resolve_routine () of the server)
                    return SymbolStack.LEVEL_MAIN + 1;
                }
            } else if (qualifiedId.qualLeft != null) {
                assert qualifiedId.qualRight != null;

                String qualLeft = Misc.getNormalizedText(qualifiedId.qualLeft);
                String qualRight = Misc.getNormalizedText(qualifiedId.qualRight);
                if (qualLeft.equals(unitOwner) && qualRight.equals(unitName)) {

                    // OK: this is a call to a procedure/function in the package being defined
                    return SymbolStack.LEVEL_MAIN + 1;
                }
            }
        }

        return -1;
    }

    @Override
    public Expr visitFunction_call(Function_callContext ctx) {

        String name = null;

        NodeList<Expr> args = visitFunction_argument(ctx.function_argument());

        int targetScopeLevel;
        Qualified_idContext qualifiedId = ctx.func_call_name().qualified_id();
        if (qualifiedId == null) {
            // in this case, function name is not qualified
            targetScopeLevel = -1;
            name = Misc.getNormalizedText(ctx.func_call_name().func_name());
        } else {

            // in this case, function name is qualified

            name = Misc.getNormalizedText(qualifiedId.name);
            targetScopeLevel = getTargetScopeLevel(qualifiedId, name);

            if (targetScopeLevel < 0) {

                // This has an owner name or package name and the target function is not the SP
                // being defined nor in the package being defined.
                // Take this as a global function call.

                String uniqName =
                        Misc.getNormalizedText(
                                qualifiedId, false); // TODO: check if this has dots or not
                ExprGlobalFuncCall ret =
                        new ExprGlobalFuncCall(ctx, uniqName, args, getSqlSerialNo());
                addToSqlUses(ret);
                semanticQuestions.put(ret, new ServerAPI.FunctionSignature(uniqName));
                rememberParallelRestriction(ret);

                return ret; // done
            }
        }

        assert name != null;
        DeclFunc decl = symbolStack.getDeclFunc(name, targetScopeLevel);
        if (decl == null) {

            if (targetScopeLevel < 0) {

                ExprGlobalFuncCall ret = new ExprGlobalFuncCall(ctx, name, args, getSqlSerialNo());
                addToSqlUses(ret);
                semanticQuestions.put(ret, new ServerAPI.FunctionSignature(name));
                rememberParallelRestriction(ret);
                return ret;
            } else {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s110
                        "no such function " + Misc.getNormalizedText(ctx.func_call_name(), false));
            }

        } else {
            if (decl.scope.level == SymbolStack.LEVEL_PREDEFINED) {
                if (SymbolStack.noParenBuiltInFunc.indexOf(name) >= 0) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s071
                            name + " must be used without parentheses");
                }

                setConnectionRequired(ctx);
                ExprBuiltinFuncCall ret =
                        new ExprBuiltinFuncCall(ctx, name, args, getSqlSerialNo());
                addToSqlUses(ret);
                return ret;
            } else {
                int res = checkArguments(args, decl.paramList);
                if (res < 0) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s009
                            "the number of arguments to function "
                                    + name
                                    + " does not match the number of its formal parameters");
                } else if (res > 0) {
                    // in this case, res indicates the index of the problematic argument.
                    throw new SemanticError(
                            Misc.getLineColumnOf(args.nodes.get(res - 1).ctx), // s010
                            "argument "
                                    + res
                                    + " to the function "
                                    + name
                                    + " must be updatable because it is to an OUT parameter");
                }

                rejectNonParallelPkgRoutineIfParallelEnabled(ctx, decl);
                ExprLocalFuncCall ret =
                        new ExprLocalFuncCall(ctx, name, args, symbolStack.getCurrentScope(), decl);
                addToLocalRoutineCalls(ret);
                return ret;
            }
        }
    }

    @Override
    public Expr visitSyntaxed_call_cast(Syntaxed_call_castContext ctx) {

        setConnectionRequired(ctx);

        Expr arg = visitExpression(ctx.argument());
        TypeSpec tySpec = (TypeSpec) visitType_spec(ctx.type_spec());
        ExprSyntaxedCallCast ret = new ExprSyntaxedCallCast(ctx, arg, tySpec, getSqlSerialNo());
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public Expr visitSyntaxed_call_chr(Syntaxed_call_chrContext ctx) {

        setConnectionRequired(ctx);

        Expr arg = visitExpression(ctx.argument());
        boolean isUtf8 = ctx.UTF8() != null;
        ExprSyntaxedCallChr ret = new ExprSyntaxedCallChr(ctx, arg, isUtf8, getSqlSerialNo());
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public Expr visitSyntaxed_call_adddate(Syntaxed_call_adddateContext ctx) {

        setConnectionRequired(ctx);

        Expr date = visitExpression(ctx.date);
        Expr delta = visitExpression(ctx.delta);
        String timeUnit = ctx.time_unit().getText();
        ExprSyntaxedCallAdddate ret =
                new ExprSyntaxedCallAdddate(ctx, date, delta, timeUnit, getSqlSerialNo());
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public Expr visitSyntaxed_call_subdate(Syntaxed_call_subdateContext ctx) {

        setConnectionRequired(ctx);

        Expr date = visitExpression(ctx.date);
        Expr delta = visitExpression(ctx.delta);
        String timeUnit = ctx.time_unit().getText();
        ExprSyntaxedCallSubdate ret =
                new ExprSyntaxedCallSubdate(ctx, date, delta, timeUnit, getSqlSerialNo());
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public Expr visitSyntaxed_call_extract(Syntaxed_call_extractContext ctx) {

        setConnectionRequired(ctx);

        String timeField = ctx.time_field().getText();
        Expr arg = visitExpression(ctx.argument());
        ExprSyntaxedCallExtract ret =
                new ExprSyntaxedCallExtract(ctx, timeField, arg, getSqlSerialNo());
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public Expr visitSyntaxed_call_position(Syntaxed_call_positionContext ctx) {

        setConnectionRequired(ctx);

        Expr sub = visitExpression(ctx.sub);
        Expr whole = visitExpression(ctx.whole);
        ExprSyntaxedCallPosition ret =
                new ExprSyntaxedCallPosition(ctx, sub, whole, getSqlSerialNo());
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public Expr visitSyntaxed_call_trim(Syntaxed_call_trimContext ctx) {

        setConnectionRequired(ctx);

        String trimDir = ctx.trim_dir() == null ? null : ctx.trim_dir().getText();
        Expr trimStr = ctx.trim_str == null ? null : visitExpression(ctx.trim_str);
        Expr str = visitExpression(ctx.str);
        ExprSyntaxedCallTrim ret =
                new ExprSyntaxedCallTrim(ctx, trimDir, trimStr, str, getSqlSerialNo());
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public Expr visitSearched_case_expression(Searched_case_expressionContext ctx) {

        NodeList<CondExpr> condParts = new NodeList<>();
        for (Searched_case_expression_when_partContext c :
                ctx.searched_case_expression_when_part()) {
            Expr cond = visitExpression(c.expression(0));
            Expr expr = visitExpression(c.expression(1));
            condParts.addNode(new CondExpr(c, cond, expr));
        }

        Expr elsePart;
        if (ctx.case_expression_else_part() == null) {
            elsePart = null;
        } else {
            elsePart = visitExpression(ctx.case_expression_else_part().expression());
        }

        return new ExprCond(ctx, condParts, elsePart);
    }

    @Override
    public Expr visitSimple_case_expression(Simple_case_expressionContext ctx) {

        symbolStack.pushSymbolTable("case_expr", null);

        Expr selector = visitExpression(ctx.expression());

        NodeList<CaseExpr> whenParts = new NodeList<>();
        for (Simple_case_expression_when_partContext c : ctx.simple_case_expression_when_part()) {
            Expr val = visitExpression(c.expression(0));
            Expr expr = visitExpression(c.expression(1));
            whenParts.addNode(new CaseExpr(c, val, expr));
        }

        Expr elsePart;
        if (ctx.case_expression_else_part() == null) {
            elsePart = null;
        } else {
            elsePart = visitExpression(ctx.case_expression_else_part().expression());
        }

        symbolStack.popSymbolTable();

        return new ExprCase(ctx, selector, whenParts, elsePart);
    }

    private ExprId visitCursor_exp(Cursor_expContext ctx, boolean excludeRefCursor, String errMsg) {

        if (ctx.qualified_id() == null) {

            assert ctx.identifier() != null; // by syntax

            ExprId cursor = visitNonFuncIdentifier(ctx.identifier());
            if (!isCursor(cursor, excludeRefCursor)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), String.format(errMsg, cursor.name));
            }

            return cursor;
        } else {
            // TODO
            throw new SemanticError(Misc.getLineColumnOf(ctx), "not implemented yet");
        }
    }

    @Override
    public AstNode visitCursor_attr_exp(Cursor_attr_expContext ctx) {

        ExprId cursor =
                visitCursor_exp(
                        ctx.cursor_exp(),
                        false, // s011, s012
                        "cursor attributes may not be read from %s which is neither a cursor nor a cursor reference");

        ExprCursorAttr.Attr attr =
                ctx.PERCENT_ISOPEN() != null
                        ? ExprCursorAttr.Attr.ISOPEN
                        : ctx.PERCENT_FOUND() != null
                                ? ExprCursorAttr.Attr.FOUND
                                : ctx.PERCENT_NOTFOUND() != null
                                        ? ExprCursorAttr.Attr.NOTFOUND
                                        : ctx.PERCENT_ROWCOUNT() != null
                                                ? ExprCursorAttr.Attr.ROWCOUNT
                                                : null;
        assert attr != null; // by syntax

        return new ExprCursorAttr(ctx, cursor, attr);
    }

    @Override
    public ExprSqlRowCount visitSql_rowcount_exp(Sql_rowcount_expContext ctx) {
        return new ExprSqlRowCount(ctx);
    }

    @Override
    public Expr visitParen_exp(Paren_expContext ctx) {
        return visitExpression(ctx.expression());
    }

    @Override
    public Expr visitSqlcode_exp(Sqlcode_expContext ctx) {
        return new ExprSqlCode(ctx, exHandlerDepth);
    }

    @Override
    public Expr visitSqlerrm_exp(Sqlerrm_expContext ctx) {
        return new ExprSqlErrm(ctx, exHandlerDepth);
    }

    @Override
    public NodeList<Decl> visitSeq_of_declare_specs(Seq_of_declare_specsContext ctx) {

        if (ctx == null) {
            return null;
        }

        Map<String, UseAndDeclLevel> saved = idUsedInCurrentDeclPart;

        // previsit declarations to support recursive or mutually recursive calls of local
        // procedures/functions.
        // The previsit and the visit record the uses of names separately because each checks the
        // redefinition of used names in the order of the declarations
        idUsedInCurrentDeclPart = new HashMap<>();
        previsitDeclarations(ctx.declare_spec());
        Map<String, UseAndDeclLevel> usedInPrevisit = idUsedInCurrentDeclPart;
        idUsedInCurrentDeclPart = new HashMap<>();

        NodeList<Decl> ret = new NodeList<>();

        for (Declare_specContext ds : ctx.declare_spec()) {
            Decl d = (Decl) visit(ds);
            assert d != null;
            ret.addNode(d);
        }

        if (topLevelStmt == CREATE_SP
                || symbolStack.getCurrentScope().level >= SymbolStack.LEVEL_MAIN + 2) {

            // NOTE: packge spec and body can have a declaration
            // which does not have a body at the top declaration level (LEVEL_MAIN + 1)

            for (Decl d : ret.nodes) {
                if (d.lackOfBody()) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(d.ctx), // s017
                            "declaration must be given a body");
                }
            }
        }

        if (topLevelStmt == CREATE_PKG_SPEC) {
            // CREATE PACKAGE statement does not have a nested scopes under the package items by its
            // syntax
            assert symbolStack.getCurrentScope().level == SymbolStack.LEVEL_MAIN + 1;

            // do not close the declaration block: declarations in pacakge body can follow
        } else {
            symbolStack.getCurrentScope().setDeclDone();
        }

        if (saved == null) {
            idUsedInCurrentDeclPart = null;
        } else {
            int currLevel = symbolStack.getCurrentScope().level;
            passUsesOfOuterNames(usedInPrevisit, currLevel, saved);
            passUsesOfOuterNames(idUsedInCurrentDeclPart, currLevel, saved);

            idUsedInCurrentDeclPart = saved;
        }

        if (ret.nodes.size() == 0) {
            return null;
        } else {
            return ret;
        }
    }

    private static void passUsesOfOuterNames(
            Map<String, UseAndDeclLevel> used, int currLevel, Map<String, UseAndDeclLevel> outer) {
        for (String name : used.keySet()) {
            UseAndDeclLevel udl = used.get(name);
            if (udl.declLevel < currLevel) {
                outer.put(name, udl);
            }
        }
    }

    @Override
    public AstNode visitConstant_decl(Constant_declContext ctx) {

        String name = Misc.getNormalizedText(ctx.identifier());

        DeclConst ret = (DeclConst) symbolStack.getPrevisitedDecl(name);
        assert ret != null && ret.ctx == ctx; // by the previsit

        if (routineDefNestLevel == 0) {
            enterPkgInit();
        }
        try {
            ret.val = visitDefault_value_part(ctx.default_value_part());
        } finally {
            if (routineDefNestLevel == 0) {
                exitPkgInit();
            }
        }
        ret.hidden = false;

        checkRedefinitionOfUsedName(name, ctx);

        return ret;
    }

    @Override
    public AstNode visitException_decl(Exception_declContext ctx) {

        // transient code. TODO: remove this ban when implementing package exception
        if (topLevelStmt != CREATE_SP
                && symbolStack.getCurrentScope().level == SymbolStack.LEVEL_MAIN + 1) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx),
                    "declaring a package exception is not supported yet");
        }

        if (ctx.COMMENT() != null) {
            if (topLevelStmt != CREATE_PKG_SPEC
                    || symbolStack.getCurrentScope().level != SymbolStack.LEVEL_MAIN + 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s099
                        "only package spec items can have a comment");
            }
        }

        String name = Misc.getNormalizedText(ctx.identifier());

        String comment = null;
        if (ctx.COMMENT() != null) {
            comment = Misc.peelCharString(ctx.CHAR_STRING().getText());
        }

        DeclException ret = new DeclException(ctx, name, comment);
        symbolStack.putDecl(name, ret);

        checkRedefinitionOfUsedName(name, ctx);

        return ret;
    }

    @Override
    public AstNode visitVariable_decl(Variable_declContext ctx) {

        String name = getVarDeclName(ctx);

        DeclVar ret = (DeclVar) symbolStack.getPrevisitedDecl(name);
        assert ret != null && ret.ctx == ctx; // by the previsit

        if (routineDefNestLevel == 0) {
            enterPkgInit();
        }
        try {
            ret.val = visitDefault_value_part(ctx.default_value_part());
        } finally {
            if (routineDefNestLevel == 0) {
                exitPkgInit();
            }
        }
        ret.hidden = false;

        checkRedefinitionOfUsedName(name, ctx);

        return ret;
    }

    @Override
    public AstNode visitCursor_decl(Cursor_declContext ctx) {

        String name = Misc.getNormalizedText(ctx.identifier());

        DeclCursor ret = (DeclCursor) symbolStack.getPrevisitedDecl(name);
        assert ret != null && ret.ctx == ctx; // by the previsit

        ret.hidden = false;

        checkRedefinitionOfUsedName(name, ctx);

        return ret;
    }

    @Override
    public DeclRoutine visitRoutine_decl(Routine_declContext ctx) {

        boolean savedParallelEnabled = parallelEnabled;
        routineDefNestLevel++;
        try {
            String name = Misc.getNormalizedText(ctx.routine_header().uniq_name().name);
            boolean isFunction = (ctx.routine_header().PROCEDURE() == null);

            DeclRoutine ret =
                    isFunction ? symbolStack.getDeclFunc(name) : symbolStack.getDeclProc(name);
            assert ret != null; // by the previsit

            routineLoopOptimizablesStack.push(ret.loopOptimizables);
            if (ret.sqlUsesOfTopLevel != null) {
                sqlUsesOfTopLevelRoutine = ret.sqlUsesOfTopLevel;
            }

            final int DECL_TOP_LEVEL = SymbolStack.LEVEL_MAIN + (topLevelStmt == CREATE_SP ? 0 : 1);
            int scopeLevel = symbolStack.getCurrentScope().level;
            if (scopeLevel == DECL_TOP_LEVEL) {
                // a local routine inherits it from the enclosing routine
                parallelEnabled = (ret.directive & DeclRoutine.DIRECTIVE_PARALLEL_ENABLE) != 0;
                sqlDataAccess = ServerConstants.SP_SQL_TYPE_NO_SQL; // reset the global variable
            }

            symbolStack.pushSymbolTable(
                    name, isFunction ? Misc.RoutineType.FUNC : Misc.RoutineType.PROC);

            // put the parameters to the symbol table and visit their default values
            NodeList<DeclParam> paramList =
                    visitParameter_list(ctx.routine_header().parameter_list());
            for (int i = 0; i < paramList.nodes.size(); i++) {
                DeclParam dp = paramList.nodes.get(i);
                if (dp.hasDefault()) {
                    // the declaration made in the previsit is the one used. Without a default
                    // value here, it keeps the one inherited from the package specification, if
                    // any (see DeclRoutine.givesBodyOf)
                    ((DeclParamIn) ret.paramList.nodes.get(i)).defaultVal =
                            ((DeclParamIn) dp).defaultVal;
                }
            }

            NodeList<Decl> decls = visitSeq_of_declare_specs(ctx.seq_of_declare_specs());

            Body body = null;
            if (ctx.body() != null) {
                body = visitBody(ctx.body());
                if (body.label != null && !body.label.equals(name)) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.body().label_name()),
                            String.format(
                                    "label does not match the %s name %s",
                                    isFunction ? "function" : "procedure", name)); // s053
                }

                if (isFunction && !controlFlowBlocked) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s016
                            "function "
                                    + ret.name
                                    + " can reach its end without returning a value");
                }
            }

            symbolStack.popSymbolTable();

            routineLoopOptimizablesStack.pop();
            if (ret.sqlUsesOfTopLevel != null) {
                sqlUsesOfTopLevelRoutine = null;
            }

            ret.decls = decls;
            ret.body = body;
            ret.sqlDataAccess =
                    (scopeLevel == DECL_TOP_LEVEL) ? sqlDataAccess : -1; // -1: irrelevant

            if (symbolStack.getCurrentScope().level > SymbolStack.LEVEL_MAIN) {
                checkRedefinitionOfUsedName(name, ctx);
            }

            return ret;
        } finally {
            routineDefNestLevel--;
            parallelEnabled = savedParallelEnabled;
        }
    }

    @Override
    public Body visitBody(BodyContext ctx) {

        boolean allFlowsBlocked;

        NodeList<Stmt> stmts = visitSeq_of_statements(ctx.seq_of_statements());
        allFlowsBlocked = controlFlowBlocked;

        NodeList<ExHandler> exHandlers = new NodeList<>();
        for (Exception_handlerContext ehc : ctx.exception_handler()) {
            exHandlers.addNode(visitException_handler(ehc));
            allFlowsBlocked = allFlowsBlocked && controlFlowBlocked;
        }

        controlFlowBlocked = allFlowsBlocked; // s017-1

        String label;
        if (ctx.label_name() == null) {
            label = null;
        } else {
            label = Misc.getNormalizedText(ctx.label_name());
        }

        return new Body(ctx, stmts, exHandlers, label);
    }

    @Override
    public NodeList<Stmt> visitSeq_of_statements(Seq_of_statementsContext ctx) {

        controlFlowBlocked = false;

        NodeList<Stmt> stmts = new NodeList<>();
        for (StatementContext sc : ctx.statement()) {
            if (controlFlowBlocked) {
                throw new SemanticError(
                        Misc.getLineColumnOf(sc), // s017
                        "unreachable statement");
            }
            stmts.addNode((Stmt) visit(sc));
        }
        // NOTE: the last statement might turn the control flow to blocked

        return stmts;
    }

    @Override
    public StmtBlock visitBlock(BlockContext ctx) {

        symbolStack.pushSymbolTable("block", null);

        String block = symbolStack.getCurrentScope().block;

        NodeList<Decl> decls = visitSeq_of_declare_specs(ctx.seq_of_declare_specs());
        Body body = visitBody(ctx.body());

        symbolStack.popSymbolTable();

        return new StmtBlock(ctx, block, decls, body);
    }

    private Expr visitQualifiedVar(Qualified_idContext ctx) {

        if (ctx.qualSingle == null) {

            // TODO: consider owner.pkg.var case
            throw new SemanticError(Misc.getLineColumnOf(ctx), "not implemented yet");
        } else {

            String fieldName = Misc.getNormalizedText(ctx.name);

            try {
                // try record.field case first
                ExprId record = visitNonFuncIdentifier(ctx.qualSingle);
                if (!isRecordId(record)) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.qualSingle), // s008
                            "field lookup is only allowed for records");
                }

                return new ExprField(ctx, record, fieldName);

            } catch (UndeclaredId e) {

                // TODO: consider pkg.var case too.
                //  currently, only serial values are considered.

                if (fieldName.equals("CURRENT_VALUE")
                        || fieldName.equals("NEXT_VALUE")
                        || fieldName.equals("CURRVAL")
                        || fieldName.equals("NEXTVAL")) {

                    setConnectionRequired(ctx);

                    String recordText = Misc.getNormalizedText(ctx.qualSingle);
                    // do not push a symbol table: no nested structure
                    ExprSerialVal ret =
                            new ExprSerialVal(
                                    ctx,
                                    recordText,
                                    (fieldName.equals("CURRENT_VALUE")
                                                    || fieldName.equals("CURRVAL"))
                                            ? ExprSerialVal.SerialVal.CURR_VAL
                                            : ExprSerialVal.SerialVal.NEXT_VAL,
                                    getSqlSerialNo());
                    addToSqlUses(ret);
                    semanticQuestions.put(ret, new ServerAPI.SerialOrNot(recordText));
                    return ret;
                } else {
                    throw hintColonForm(e, Misc.getNormalizedText(ctx.qualSingle), fieldName);
                }
            }
        }

        // TODO: try (owner.)pkg.var cases with API IdType
    }

    private AstNode visitQualifiedId(Qualified_idContext ctx) {

        if (ctx.qualSingle == null) {

            // TODO: consider owner.pkg.var and owner.pkg.const cases
            throw new SemanticError(Misc.getLineColumnOf(ctx), "not implemented yet");
        } else {

            String fieldName = Misc.getNormalizedText(ctx.name);

            try {
                ExprId record = visitNonFuncIdentifier(ctx.qualSingle);
                if (!isRecordId(record)) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.qualSingle), // s008
                            "field lookup is only allowed for records");
                }

                return new ExprField(ctx, record, fieldName);

            } catch (UndeclaredId e) {

                // TODO consider pkg.var and pkg.const cases too

                String msg = e.getMessage();

                if (fieldName.equals("CURRENT_VALUE")
                        || fieldName.equals("NEXT_VALUE")
                        || fieldName.equals("CURRVAL")
                        || fieldName.equals("NEXTVAL")) {

                    setConnectionRequired(ctx);

                    String recordText = Misc.getNormalizedText(ctx.qualSingle);
                    // do not push a symbol table: no nested structure
                    ExprSerialVal ret =
                            new ExprSerialVal(
                                    ctx,
                                    recordText,
                                    (fieldName.equals("CURRENT_VALUE")
                                                    || fieldName.equals("CURRVAL"))
                                            ? ExprSerialVal.SerialVal.CURR_VAL
                                            : ExprSerialVal.SerialVal.NEXT_VAL,
                                    getSqlSerialNo());
                    addToSqlUses(ret);
                    semanticQuestions.put(ret, new ServerAPI.SerialOrNot(recordText));
                    return ret;
                } else {
                    throw hintColonForm(
                            e,
                            Misc.getNormalizedText(ctx.qualSingle),
                            fieldName); // s007: undeclared id ...
                }
            }
        }
    }

    private ExName visitQualifiedException(Qualified_idContext ctx) {
        // TODO
        throw new SemanticError(Misc.getLineColumnOf(ctx), "not implemented yet");
    }

    private AstNode visitQualifiedCursor(Qualified_idContext ctx) {
        // TODO
        throw new SemanticError(Misc.getLineColumnOf(ctx), "not implemented yet");
    }

    private AstNode visitQualifiedColumnOrVar(Qualified_idContext ctx) {
        // TODO
        throw new SemanticError(Misc.getLineColumnOf(ctx), "not implemented yet");
    }

    private AstNode visitQualifiedRow(Qualified_idContext ctx) {
        // TODO
        throw new SemanticError(Misc.getLineColumnOf(ctx), "not implemented yet");
    }

    @Override
    public AstNode visitQualified_id(Qualified_idContext ctx) {

        // parent of this qualified_id parse tree node can only be an atom because
        // the following syntactically possible cases handle their qualified_id node in their own
        // way
        // without using dynamic dispatch of the visitor pattern.
        //  . assign_target: see visitAssign_target()
        //  . proc_call_name: see visitProcedure_call()
        //  . exception_name: see visitException_name()
        //  . cursor_exp: see visitCursor_exp()
        //  . percent_type: see visitPercent_type()
        //  . percent_rowtype: see visitPercent_rowtype()
        ParserRuleContext parent = ctx.getParent();
        assert parent instanceof AtomContext;

        return visitQualifiedId(ctx);
    }

    @Override
    public Expr visitCorrelation_field_exp(Correlation_field_expContext ctx) {
        Correlation_fieldContext cf = ctx.correlation_field();
        return visitCorrelationField(
                Misc.getNormalizedText(cf.record), Misc.getNormalizedText(cf.field), cf);
    }

    @Override
    public StmtAssign visitAssignment_statement(Assignment_statementContext ctx) {

        Expr target = visitExpression(ctx.assign_target());
        Expr val = visitExpression(ctx.expression());

        return new StmtAssign(ctx, target, val);
    }

    @Override
    public Expr visitAssign_target(Assign_targetContext ctx) {

        if (ctx.correlation_field() != null) {

            Correlation_fieldContext cf = ctx.correlation_field();
            ExprField field =
                    visitCorrelationField(
                            Misc.getNormalizedText(cf.record),
                            Misc.getNormalizedText(cf.field),
                            cf);
            // A correlation name is read only in the block. The procedure the engine makes for the
            // block assigns its fields first: it is compiled without correlation names, where the
            // record is an ordinary variable.
            if (!field.isAssignableTo()) {
                throw new SemanticError(
                        Misc.getLineColumnOf(cf), // s080
                        field.name() + " is not updatable");
            }

            return field;
        } else if (ctx.qualified_id() == null) {

            assert ctx.identifier() != null; // by syntax

            ExprId id = visitNonFuncIdentifier(ctx.identifier()); // s018: undeclared id ...
            if (!id.isAssignableTo()) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.identifier()), // s019
                        Misc.getNormalizedText(ctx.identifier()) + " is not updatable");
            }

            return id;
        } else {

            Expr e = (Expr) visitQualifiedVar(ctx.qualified_id()); // s079: undeclared id ...
            if (e instanceof ExprField) {
                ExprField field = (ExprField) e;
                if (!field.isAssignableTo()) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.qualified_id()), // s080
                            field.name() + " is not updatable");
                }

                return field;
            } else if (e instanceof ExprSerialVal) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.qualified_id()), // s081
                        "serial value is not updatable");
            } else {
                throw new RuntimeException("unreachable");
            }
        }
    }

    @Override
    public Expr visitIdentifier(IdentifierContext ctx) {
        String name = Misc.getNormalizedText(ctx);

        if (name.length() > ID_LEN_MAX) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s094
                    "identifier length may not exceed " + ID_LEN_MAX);
        }

        Decl decl = symbolStack.getDeclForIdExpr(name);
        if (decl == null) {

            if (idUsedInCurrentDeclPart != null) {
                idUsedInCurrentDeclPart.put(
                        name, new UseAndDeclLevel(ctx, SymbolStack.LEVEL_PREDEFINED));
            }

            // this must be a global function call, otherwise an error

            Expr ret = null;

            List<ServerAPI.Question> answered =
                    ServerAPI.getGlobalSemantics(
                            Arrays.asList(new ServerAPI.FunctionSignature(name)));
            assert answered.size() == 1;
            ServerAPI.Question q = answered.get(0);
            if (q.errCode == 0) {

                ServerAPI.FunctionSignature fs = (ServerAPI.FunctionSignature) q;
                assert name.equals(fs.name);

                if (fs.params == null || fs.params.length == 0) {

                    if (fs.retType.type == com.cubrid.jsp.data.DBType.DB_RESULTSET) {
                        throw new SemanticError( // s439
                                Misc.getLineColumnOf(ctx),
                                "a function that returns a query result set cannot be called from PL/CSQL."
                                        + " Use JDBC CallableStatement to call it");
                    }

                    if (!DBTypeAdapter.isSupported(fs.retType.type)) {
                        String sqlType = DBTypeAdapter.getSqlTypeName(fs.retType.type);
                        throw new SemanticError( // s437
                                Misc.getLineColumnOf(ctx),
                                "function '"
                                        + name
                                        + "' uses unsupported type "
                                        + sqlType
                                        + " as its return type");
                    }

                    Type retType = DBTypeAdapter.getValueType(iStore, fs.retType.type);

                    ExprGlobalFuncCall egfc =
                            new ExprGlobalFuncCall(ctx, name, EMPTY_ARGS, getSqlSerialNo());
                    addToSqlUses(egfc);
                    egfc.decl =
                            new DeclFunc(
                                    null, // ctx
                                    name,
                                    null, // comment
                                    null, // sqlUsesOfTopLevel
                                    null, // loopOptimizables
                                    true,
                                    EMPTY_PARAMS,
                                    0, // directive
                                    TypeSpec.getBogus(iStore, retType));
                    ret = egfc;

                    if (Misc.isEmptyStr(fs.targetClass)) {
                        // it is a JSP.
                        setConnectionRequired(ctx);
                    } else {
                        // PL/CSQL SF call: call it directly as calls with parentheses do
                        rejectIfParallelEnabled(ctx);
                        egfc.targetClass = fs.targetClass;
                        egfc.uniqueName = fs.uniqueName;
                        referencedClasses.add(fs.targetClass);
                        referencedMethods.add(Misc.methodKey(fs.targetClass, fs.uniqueName));
                    }
                }
            }

            if (ret == null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s094
                        "undeclared identifier '" + name + "'");
            }

            return ret;
        } else {
            Scope scope = symbolStack.getCurrentScope();
            if (idUsedInCurrentDeclPart != null && decl.scope.level < scope.level) {
                idUsedInCurrentDeclPart.put(name, new UseAndDeclLevel(ctx, decl.scope.level));
            }

            if (decl instanceof DeclId) {
                return new ExprId(ctx, name, scope, (DeclId) decl);
            } else if (decl instanceof DeclFunc) {
                if (decl.scope.level == SymbolStack.LEVEL_PREDEFINED) {
                    setConnectionRequired(ctx);
                    ExprBuiltinFuncCall ret =
                            new ExprBuiltinFuncCall(ctx, name, EMPTY_ARGS, getSqlSerialNo());
                    addToSqlUses(ret);
                    return ret;
                } else {
                    rejectNonParallelPkgRoutineIfParallelEnabled(ctx, (DeclFunc) decl);
                    return new ExprLocalFuncCall(ctx, name, EMPTY_ARGS, scope, (DeclFunc) decl);
                }
            }
        }

        assert false : "unreachable";
        throw new RuntimeException("unreachable");
    }

    @Override
    public Expr visitReserved_builtin_func(Reserved_builtin_funcContext ctx) {
        String name = Misc.getNormalizedText(ctx);

        Decl decl = symbolStack.getDeclForIdExpr(name);
        assert decl != null;
        Scope scope = symbolStack.getCurrentScope();
        if (idUsedInCurrentDeclPart != null && decl.scope.level < scope.level) {
            idUsedInCurrentDeclPart.put(name, new UseAndDeclLevel(ctx, decl.scope.level));
        }

        if (decl instanceof DeclId) {
            return new ExprId(ctx, name, scope, (DeclId) decl);
        } else if (decl instanceof DeclFunc) {
            if (decl.scope.level == SymbolStack.LEVEL_PREDEFINED) {
                setConnectionRequired(ctx);
                ExprBuiltinFuncCall ret =
                        new ExprBuiltinFuncCall(ctx, name, EMPTY_ARGS, getSqlSerialNo());
                addToSqlUses(ret);
                return ret;
            } else {
                rejectNonParallelPkgRoutineIfParallelEnabled(ctx, (DeclFunc) decl);
                return new ExprLocalFuncCall(ctx, name, EMPTY_ARGS, scope, (DeclFunc) decl);
            }
        }

        assert false : "unreachable";
        throw new RuntimeException("unreachable");
    }

    @Override
    public Stmt visitContinue_statement(Continue_statementContext ctx) {

        if (!within(ctx, Loop_statementContext.class)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s020
                    "continue statements must be in a loop");
        }

        Label_nameContext lnc = ctx.label_name();
        DeclLabel declLabel;
        if (lnc == null) {
            declLabel = null;
        } else {
            String label = Misc.getNormalizedText(lnc);
            declLabel = symbolStack.getDeclLabel(label);
            if (declLabel == null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(lnc), // s021
                        "undeclared label " + label);
            }
        }

        if (ctx.expression() == null) {
            controlFlowBlocked = true; // s017-2
            return new StmtContinue(ctx, declLabel);
        } else {
            Expr cond = visitExpression(ctx.expression());
            CondStmt cs = new CondStmt(ctx, cond, new StmtContinue(ctx, declLabel));
            return new StmtIf(ctx, true, new NodeList<CondStmt>().addNode(cs), null);
        }
    }

    @Override
    public Stmt visitExit_statement(Exit_statementContext ctx) {

        if (!within(ctx, Loop_statementContext.class)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s022
                    "exit statements must be in a loop");
        }

        DeclLabel declLabel;
        Label_nameContext lnc = ctx.label_name();
        if (lnc == null) {
            declLabel = null;
        } else {
            String label = Misc.getNormalizedText(lnc);
            declLabel = symbolStack.getDeclLabel(label);
            if (declLabel == null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(lnc), // s023
                        "undeclared label " + label);
            }
        }

        if (ctx.expression() == null) {
            controlFlowBlocked = true; // s107-9
            return new StmtExit(ctx, declLabel);
        } else {
            Expr cond = visitExpression(ctx.expression());
            CondStmt cs = new CondStmt(ctx, cond, new StmtExit(ctx, declLabel));
            return new StmtIf(ctx, true, new NodeList<CondStmt>().addNode(cs), null);
        }
    }

    @Override
    public StmtIf visitIf_statement(If_statementContext ctx) {

        boolean allFlowsBlocked;

        NodeList<CondStmt> condParts = new NodeList<>();

        Expr cond = visitExpression(ctx.expression());
        NodeList<Stmt> stmts = visitSeq_of_statements(ctx.seq_of_statements());
        allFlowsBlocked = controlFlowBlocked;
        condParts.addNode(new CondStmt(ctx.expression(), cond, stmts));

        for (Elsif_partContext c : ctx.elsif_part()) {
            cond = visitExpression(c.expression());
            stmts = visitSeq_of_statements(c.seq_of_statements());
            allFlowsBlocked = allFlowsBlocked && controlFlowBlocked;
            condParts.addNode(new CondStmt(c.expression(), cond, stmts));
        }

        NodeList<Stmt> elsePart;
        if (ctx.else_part() == null) {
            elsePart = null;
            allFlowsBlocked = false;
        } else {
            elsePart = visitSeq_of_statements(ctx.else_part().seq_of_statements());
            allFlowsBlocked = allFlowsBlocked && controlFlowBlocked;
        }

        controlFlowBlocked = allFlowsBlocked; // s017-3

        return new StmtIf(ctx, true, condParts, elsePart);
    }

    @Override
    public StmtBasicLoop visitStmt_basic_loop(Stmt_basic_loopContext ctx) {

        boolean outermostLoop = (loopOptimizables == null);
        if (outermostLoop) {
            loopOptimizables = new StmtLoop.LoopOptimizables();
        }

        symbolStack.pushSymbolTable("loop", null);

        DeclLabel declLabel = visitLabel_decl(ctx.label_decl());
        if (declLabel != null) {
            symbolStack.putDeclLabel(declLabel.name, declLabel);
        }

        NodeList<Stmt> stmts = visitSeq_of_statements(ctx.seq_of_statements());
        controlFlowBlocked =
                false; // every loop is assumed not to block control flow in generated Java code

        symbolStack.popSymbolTable();

        StmtBasicLoop ret =
                new StmtBasicLoop(ctx, outermostLoop ? loopOptimizables : null, declLabel, stmts);
        if (outermostLoop) {
            loopOptimizables = null;
        }
        return ret;
    }

    @Override
    public DeclLabel visitLabel_decl(Label_declContext ctx) {

        if (ctx == null) {
            return null;
        }

        String name = Misc.getNormalizedText(ctx.label_name());

        return new DeclLabel(ctx, name);
    }

    @Override
    public StmtWhileLoop visitStmt_while_loop(Stmt_while_loopContext ctx) {

        boolean outermostLoop = (loopOptimizables == null);
        if (outermostLoop) {
            loopOptimizables = new StmtLoop.LoopOptimizables();
        }

        symbolStack.pushSymbolTable("while", null);

        DeclLabel declLabel = visitLabel_decl(ctx.label_decl());
        if (declLabel != null) {
            symbolStack.putDeclLabel(declLabel.name, declLabel);
        }

        Expr cond = visitExpression(ctx.expression());
        NodeList<Stmt> stmts = visitSeq_of_statements(ctx.seq_of_statements());
        controlFlowBlocked =
                false; // every loop is assumed not to block control flow in generated Java code

        symbolStack.popSymbolTable();

        StmtWhileLoop ret =
                new StmtWhileLoop(
                        ctx, outermostLoop ? loopOptimizables : null, declLabel, cond, stmts);
        if (outermostLoop) {
            loopOptimizables = null;
        }
        return ret;
    }

    @Override
    public StmtForIterLoop visitStmt_for_iter_loop(Stmt_for_iter_loopContext ctx) {

        symbolStack.pushSymbolTable("for_iter", null);

        String iter = Misc.getNormalizedText(ctx.iterator().index_name());

        boolean reverse = (ctx.iterator().REVERSE() != null);

        // the following must be done before putting the iterator variable to the symbol stack
        Expr lowerBound = visitLower_bound(ctx.iterator().lower_bound());
        Expr upperBound = visitUpper_bound(ctx.iterator().upper_bound());
        Expr step = visitStep(ctx.iterator().step());

        // NOTE: loopOptimizables must be set after visiting lower bound, upper bound, and step
        // because they are calculated only once for the loop
        boolean outermostLoop = (loopOptimizables == null);
        if (outermostLoop) {
            loopOptimizables = new StmtLoop.LoopOptimizables();
        }

        DeclForIter iterDecl = new DeclForIter(ctx.iterator().index_name(), iter);
        symbolStack.putDecl(iter, iterDecl);

        DeclLabel declLabel = visitLabel_decl(ctx.label_decl());
        if (declLabel != null) {
            symbolStack.putDeclLabel(declLabel.name, declLabel);
        }

        NodeList<Stmt> stmts = visitSeq_of_statements(ctx.seq_of_statements());
        controlFlowBlocked =
                false; // every loop is assumed not to block control flow in generated Java code

        symbolStack.popSymbolTable();

        StmtForIterLoop ret =
                new StmtForIterLoop(
                        ctx,
                        outermostLoop ? loopOptimizables : null,
                        declLabel,
                        iterDecl,
                        reverse,
                        lowerBound,
                        upperBound,
                        step,
                        stmts);
        if (outermostLoop) {
            loopOptimizables = null;
        }
        return ret;
    }

    @Override
    public Expr visitLower_bound(Lower_boundContext ctx) {
        return visitExpression(ctx.concatenation());
    }

    @Override
    public Expr visitUpper_bound(Upper_boundContext ctx) {
        return visitExpression(ctx.concatenation());
    }

    @Override
    public Expr visitStep(StepContext ctx) {
        if (ctx == null) {
            return null;
        }

        return visitExpression(ctx.concatenation());
    }

    @Override
    public StmtForCursorLoop visitStmt_for_cursor_loop(Stmt_for_cursor_loopContext ctx) {

        boolean outermostLoop = (loopOptimizables == null);
        if (outermostLoop) {
            loopOptimizables = new StmtLoop.LoopOptimizables();
        }

        setConnectionRequired(ctx);

        symbolStack.pushSymbolTable("for_cursor_loop", null);

        ExprId cursor =
                visitCursor_exp(
                        ctx.for_cursor().cursor_exp(),
                        true, // s025
                        "%s is not a cursor");
        DeclCursor declCursor = (DeclCursor) cursor.decl;

        NodeList<Expr> args = visitExpressions(ctx.for_cursor().expressions());

        if (declCursor.paramList.nodes.size() != args.nodes.size()) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx.for_cursor().cursor_exp()), // s026
                    "the number of arguments to cursor "
                            + Misc.getNormalizedText(ctx.for_cursor().cursor_exp(), false)
                            + " does not match the number of its declared formal parameters");
        }

        String record = Misc.getNormalizedText(ctx.for_cursor().record_name());

        String label;
        DeclLabel declLabel = visitLabel_decl(ctx.label_decl());
        if (declLabel == null) {
            label = null;
        } else {
            label = declLabel.name;
            symbolStack.putDeclLabel(label, declLabel);
        }

        TypeRecord recTy =
                TypeRecord.getInstance(iStore, declCursor.name, declCursor.staticSql.selectList);
        DeclVar recDecl =
                new DeclVar(
                        ctx.for_cursor().record_name(),
                        record,
                        null, // comment
                        new TypeSpec(null, recTy),
                        false,
                        null);
        symbolStack.putDecl(record, recDecl);

        NodeList<Stmt> stmts = visitSeq_of_statements(ctx.seq_of_statements());
        controlFlowBlocked =
                false; // every loop is assumed not to block control flow in generated Java code

        symbolStack.popSymbolTable();

        StmtForCursorLoop ret =
                new StmtForCursorLoop(
                        ctx,
                        outermostLoop ? loopOptimizables : null,
                        cursor,
                        args,
                        label,
                        record,
                        recTy,
                        stmts,
                        getSqlSerialNo());
        if (outermostLoop) {
            loopOptimizables = null;
        }
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public StmtForSqlLoop visitStmt_for_static_sql_loop(Stmt_for_static_sql_loopContext ctx) {

        boolean outermostLoop = (loopOptimizables == null);
        if (outermostLoop) {
            loopOptimizables = new StmtLoop.LoopOptimizables();
        }

        setConnectionRequired(ctx);

        symbolStack.pushSymbolTable("for_s_sql_loop", null);

        ParserRuleContext recNameCtx = ctx.for_static_sql().record_name();
        Static_sqlContext selectCtx = ctx.for_static_sql().static_sql();

        String record = Misc.getNormalizedText(recNameCtx);

        SqlSemantics sws = getSqlSemanticsFromServer(selectCtx);
        assert sws != null;
        if (sws.kind != ServerConstants.CUBRID_STMT_SELECT) {
            throw new SemanticError(
                    Misc.getLineColumnOf(selectCtx), // s066
                    "Static SQLs in FOR loop iterators must be SELECT statements");
        }
        if (sws.intoTargetStrs != null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(selectCtx), // s027
                    "SELECT in a FOR loop may not have an INTO clause");
        }
        StaticSql staticSql = checkAndConvertStaticSql(true, sws, selectCtx);

        String label;
        DeclLabel declLabel = visitLabel_decl(ctx.label_decl());
        if (declLabel == null) {
            label = null;
        } else {
            label = declLabel.name;
            symbolStack.putDeclLabel(label, declLabel);
        }

        TypeRecord recTy = TypeRecord.getInstance(iStore, record, staticSql.selectList);
        DeclVar declForRecord =
                new DeclVar(recNameCtx, record, null, new TypeSpec(null, recTy), false, null);
        symbolStack.putDecl(record, declForRecord);

        NodeList<Stmt> stmts = visitSeq_of_statements(ctx.seq_of_statements());

        // every loop is assumed not to block control flow in generated Java code
        controlFlowBlocked = false;

        symbolStack.popSymbolTable();

        StmtForStaticSqlLoop ret =
                new StmtForStaticSqlLoop(
                        ctx,
                        outermostLoop ? loopOptimizables : null,
                        label,
                        declForRecord,
                        staticSql,
                        stmts,
                        getSqlSerialNo());
        if (outermostLoop) {
            loopOptimizables = null;
        }
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public StmtNull visitNull_statement(Null_statementContext ctx) {
        return new StmtNull(ctx);
    }

    @Override
    public StmtRaise visitRaise_statement(Raise_statementContext ctx) {

        ExName exName = visitException_name(ctx.exception_name());
        if (exName == null) {
            if (!within(ctx, Exception_handlerContext.class)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s028
                        "raise statements without an exception name can only be in an exception handler");
            }
        }

        controlFlowBlocked = true; // s017-4
        return new StmtRaise(ctx, exName, exHandlerDepth);
    }

    @Override
    public ExName visitException_name(Exception_nameContext ctx) {

        if (ctx == null) {
            return null;
        }

        if (ctx.qualified_id() == null) {

            assert ctx.identifier() != null;

            String name = Misc.getNormalizedText(ctx.identifier());
            DeclException decl = symbolStack.getDeclException(name);
            if (decl == null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s029
                        "undeclared exception " + name);
            }

            Scope scope = symbolStack.getCurrentScope();

            return new ExName(ctx, name, scope, decl);
        } else {

            return visitQualifiedException(ctx.qualified_id());
        }
    }

    @Override
    public StmtReturn visitReturn_statement(Return_statementContext ctx) {

        controlFlowBlocked = true; // s017-5

        Misc.RoutineType routineType = symbolStack.getCurrentScope().routineType;
        if (ctx.expression() == null) {
            if (routineType == Misc.RoutineType.FUNC) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s030
                        "function "
                                + symbolStack.getCurrentScope().routine
                                + " must return a value");
            }
            return new StmtReturn(ctx, null, null);
        } else {
            if (routineType == Misc.RoutineType.PROC) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s031
                        "procedure "
                                + symbolStack.getCurrentScope().routine
                                + " may not return a value");
            }
            if (routineType == Misc.RoutineType.PKG_INIT) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s113
                        "package initialization block may not return a value");
            }

            String routine = symbolStack.getCurrentScope().routine;
            DeclFunc df = symbolStack.getDeclFunc(routine);
            assert df != null;
            return new StmtReturn(ctx, visitExpression(ctx.expression()), df.retTypeSpec);
        }
    }

    @Override
    public AstNode visitSimple_case_statement(Simple_case_statementContext ctx) {

        boolean allFlowsBlocked = true;

        symbolStack.pushSymbolTable("case_stmt", null);
        int level = symbolStack.getCurrentScope().level;

        Expr selector = visitExpression(ctx.expression());

        NodeList<CaseStmt> whenParts = new NodeList<>();
        for (Simple_case_statement_when_partContext c : ctx.simple_case_statement_when_part()) {
            Expr val = visitExpression(c.expression());
            NodeList<Stmt> stmts = visitSeq_of_statements(c.seq_of_statements());
            allFlowsBlocked = allFlowsBlocked && controlFlowBlocked;
            whenParts.addNode(new CaseStmt(c, val, stmts));
        }

        NodeList<Stmt> elsePart;
        if (ctx.case_statement_else_part() == null) {
            elsePart = null;
            // allFlowsBlocked = allFlowsBlocked && true;
        } else {
            elsePart = visitSeq_of_statements(ctx.case_statement_else_part().seq_of_statements());
            allFlowsBlocked = allFlowsBlocked && controlFlowBlocked;
        }

        symbolStack.popSymbolTable();

        controlFlowBlocked = allFlowsBlocked; // s017-6
        return new StmtCase(ctx, level, selector, whenParts, elsePart);
    }

    @Override
    public StmtIf visitSearched_case_statement(Searched_case_statementContext ctx) {

        boolean allFlowsBlocked = true;

        NodeList<CondStmt> condParts = new NodeList<>();
        for (Searched_case_statement_when_partContext c : ctx.searched_case_statement_when_part()) {
            Expr cond = visitExpression(c.expression());
            NodeList<Stmt> stmts = visitSeq_of_statements(c.seq_of_statements());
            allFlowsBlocked = allFlowsBlocked && controlFlowBlocked;
            condParts.addNode(new CondStmt(c, cond, stmts));
        }

        NodeList<Stmt> elsePart;
        if (ctx.case_statement_else_part() == null) {
            elsePart = null;
            // allFlowsBlocked = allFlowsBlocked && true;
        } else {
            elsePart = visitSeq_of_statements(ctx.case_statement_else_part().seq_of_statements());
            allFlowsBlocked = allFlowsBlocked && controlFlowBlocked;
        }

        controlFlowBlocked = allFlowsBlocked; // s017-7
        return new StmtIf(ctx, false, condParts, elsePart);
    }

    @Override
    public StmtRaiseAppErr visitRaise_application_error_statement(
            Raise_application_error_statementContext ctx) {

        Expr errCode = visitExpression(ctx.err_code());
        Expr errMsg = visitExpression(ctx.err_msg());

        controlFlowBlocked = true; // s017-8
        return new StmtRaiseAppErr(ctx, errCode, errMsg);
    }

    @Override
    public StmtStaticSql visitStatic_sql(Static_sqlContext ctx) {

        setConnectionRequired(ctx);

        SqlSemantics sws = getSqlSemanticsFromServer(ctx);
        assert sws != null;
        StaticSql staticSql = checkAndConvertStaticSql(true, sws, ctx);
        if (staticSql.kind == ServerConstants.CUBRID_STMT_SELECT) {
            if (staticSql.intoTargetList == null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s055
                        "SELECT statement must have an INTO clause");
            }
        }

        int level = symbolStack.getCurrentScope().level + 1;
        StmtStaticSql ret = new StmtStaticSql(ctx, level, staticSql, getSqlSerialNo());
        addToSqlUses(ret);
        return ret;
    }

    @Override
    public AstNode visitClose_statement(Close_statementContext ctx) {

        setConnectionRequired(ctx);

        ExprId cursor =
                visitCursor_exp(
                        ctx.cursor_exp(),
                        false, // s032, s033
                        "%s may not be closed because it is neither a cursor nor a cursor reference");

        return new StmtCursorClose(ctx, cursor);
    }

    @Override
    public AstNode visitOpen_statement(Open_statementContext ctx) {

        setConnectionRequired(ctx);

        ExprId cursor =
                visitCursor_exp(
                        ctx.cursor_exp(),
                        true, // s034, s035
                        "%s may not be opened because it is not a cursor");
        DeclCursor decl = (DeclCursor) cursor.decl;

        NodeList<Expr> args = visitExpressions(ctx.expressions());

        if (decl.paramList.nodes.size() != args.nodes.size()) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx.expressions()), // s036
                    "the number of arguments to cursor "
                            + Misc.getNormalizedText(ctx.cursor_exp())
                            + " does not match the number of its declared formal parameters");
        }

        return new StmtCursorOpen(ctx, cursor, args);
    }

    @Override
    public NodeList<Expr> visitExpressions(ExpressionsContext ctx) {

        if (ctx == null) {
            return EMPTY_ARGS;
        }

        NodeList<Expr> ret = new NodeList<>();
        for (ExpressionContext e : ctx.expression()) {
            ret.addNode(visitExpression(e));
        }

        return ret;
    }

    @Override
    public AstNode visitFetch_statement(Fetch_statementContext ctx) {

        setConnectionRequired(ctx);

        ExprId cursor =
                visitCursor_exp(
                        ctx.cursor_exp(),
                        false, // s037, s038
                        "%s may not be fetched becaused it is neither a cursor nor a cursor reference");

        // s060: undeclared id ...
        // s039: variables to store fetch results must be updatable
        NodeList<Expr> intoTargetList = visitInto_clause(ctx.into_clause());

        List<Type> columnTypeList;
        if (cursor.decl instanceof DeclCursor) {
            if (intoTargetList.nodes.size()
                    != ((DeclCursor) cursor.decl).staticSql.selectList.size()) {
                throw new SemanticError(
                        Misc.getLineColumnOf(cursor.ctx), // s059
                        "the number of columns of the cursor must be equal to the number of into-variables");
            }

            columnTypeList = ((DeclCursor) cursor.decl).staticSql.getColumnTypeList();
            assert columnTypeList != null;
        } else {
            // id is SYS_REFCURSOR variable
            // column types are hard to figure out in general because the SELECT statement executed
            // is decided at runtime
            columnTypeList = null;
        }

        return new StmtCursorFetch(ctx, cursor, columnTypeList, intoTargetList.nodes);
    }

    @Override
    public StmtOpenFor visitOpen_for_statement(Open_for_statementContext ctx) {

        setConnectionRequired(ctx);

        ExprId refCursor = visitNonFuncIdentifier(ctx.identifier()); // s040: undeclared id ...
        if (!refCursor.isAssignableTo()) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx.identifier()), // s041
                    "identifier in an OPEN-FOR statement must be updatable");
        }
        if (((DeclIdTypeDeclared) refCursor.decl).typeSpec().type != Type.SYS_REFCURSOR) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx.identifier()), // s042
                    "identifier in an OPEN-FOR statement must be of SYS_REFCURSOR type");
        }

        if (ctx.static_sql() == null) {
            // dynamic case

            Expr dynSql = visitExpression(ctx.dyn_sql().expression());

            NodeList<Expr> usedExprList;
            Restricted_using_clauseContext usingClause = ctx.restricted_using_clause();
            if (usingClause == null) {
                usedExprList = null;
            } else {
                usedExprList = visitRestricted_using_clause(usingClause);
            }

            return new StmtOpenForDynamic(ctx, refCursor, dynSql, usedExprList);
        } else {
            // static case

            SqlSemantics sws = getSqlSemanticsFromServer(ctx.static_sql());
            assert sws != null;
            assert sws.kind == ServerConstants.CUBRID_STMT_SELECT; // by syntax
            if (sws.intoTargetStrs != null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.static_sql()), // s043
                        "SQL in an OPEN-FOR statement may not have an INTO clause");
            }
            StaticSql staticSql = checkAndConvertStaticSql(true, sws, ctx.static_sql());

            return new StmtOpenForStatic(ctx, refCursor, staticSql);
        }
    }

    @Override
    public StmtCommit visitCommit_statement(Commit_statementContext ctx) {
        setConnectionRequired(ctx);
        setSqlDataAccess(ServerConstants.SP_SQL_TYPE_CONTAINS_SQL);
        return new StmtCommit(ctx);
    }

    @Override
    public StmtRollback visitRollback_statement(Rollback_statementContext ctx) {
        setConnectionRequired(ctx);
        setSqlDataAccess(ServerConstants.SP_SQL_TYPE_CONTAINS_SQL);
        return new StmtRollback(ctx);
    }

    private static final Set<String> dbmsOutputProc =
            new HashSet<>(
                    Arrays.asList(
                            "DISABLE",
                            "ENABLE",
                            "GET_LINE",
                            "GET_LINES",
                            "NEW_LINE",
                            "PUT_LINE",
                            "PUT"));

    @Override
    public Stmt visitProcedure_call(Procedure_callContext ctx) {

        String name = null;

        NodeList<Expr> args = visitFunction_argument(ctx.function_argument());

        int targetScopeLevel;
        Qualified_idContext qualifiedId = ctx.proc_call_name().qualified_id();
        if (qualifiedId == null) {

            // in this case, procedure name is not qualified
            targetScopeLevel = -1;
            name = Misc.getNormalizedText(ctx.proc_call_name().identifier());

            if (ctx.proc_call_name().DBMS_OUTPUT() != null) {

                if (dbmsOutputProc.contains(name)) {

                    if (parallelEnabled) {
                        throw new SemanticError(
                                Misc.getLineColumnOf(ctx),
                                getDescOfCodeUnderParallelEnable()
                                        + " cannot use DBMS_OUTPUT package");
                    }

                    // DBMS_OUTPUT is not an actual package but just a syntactic "ornament" to ease
                    // migration from Oracle, in the current implementation.
                    // NOTE: users cannot define a procedure of this name because of '$'
                    name = "DBMS_OUTPUT$" + name;
                } else {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s112
                            "no such procedure "
                                    + Misc.getNormalizedText(ctx.proc_call_name(), false));
                }
            }

        } else {

            // in this case, procedure name is qualified

            name = Misc.getNormalizedText(qualifiedId.name);
            targetScopeLevel = getTargetScopeLevel(qualifiedId, name);

            if (targetScopeLevel < 0) {

                // This has an owner name or package name and the target procedure is not the SP
                // being defined nor in the package being defined.
                // Take this as a global procedure call.

                String uniqName = Misc.getNormalizedText(qualifiedId, false);
                StmtGlobalProcCall ret =
                        new StmtGlobalProcCall(ctx, uniqName, args, getSqlSerialNo());
                addToSqlUses(ret);
                semanticQuestions.put(ret, new ServerAPI.ProcedureSignature(uniqName));
                rememberParallelRestriction(ret);

                return ret; // done
            }
        }

        assert name != null;
        DeclProc decl = symbolStack.getDeclProc(name, targetScopeLevel);
        if (decl == null) {

            if (targetScopeLevel < 0) {

                StmtGlobalProcCall ret = new StmtGlobalProcCall(ctx, name, args, getSqlSerialNo());
                addToSqlUses(ret);
                semanticQuestions.put(ret, new ServerAPI.ProcedureSignature(name));
                rememberParallelRestriction(ret);
                return ret;
            } else {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s111
                        "no such procedure " + Misc.getNormalizedText(ctx.proc_call_name(), false));
            }

        } else {
            int res = checkArguments(args, decl.paramList);
            if (res < 0) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s044
                        "the number of arguments to procedure "
                                + Misc.detachPkgName(name)
                                + " does not match the number of its formal parameters");
            } else if (res > 0) {
                // in this case, res indicates the index of the problematic argument.
                throw new SemanticError(
                        Misc.getLineColumnOf(args.nodes.get(res - 1).ctx), // s045
                        "argument "
                                + res
                                + " to the procedure "
                                + Misc.detachPkgName(name)
                                + " must be updatable because it is to an OUT parameter");
            }

            rejectNonParallelPkgRoutineIfParallelEnabled(ctx, decl);
            StmtLocalProcCall ret =
                    new StmtLocalProcCall(ctx, name, args, symbolStack.getCurrentScope(), decl);
            addToLocalRoutineCalls(ret);
            return ret;
        }
    }

    @Override
    public StmtExecImme visitExecute_immediate(Execute_immediateContext ctx) {

        setConnectionRequired(ctx);

        Expr dynSql = visitExpression(ctx.dyn_sql().expression());

        NodeList<Expr> intoTargetList;
        Into_clauseContext intoClause = ctx.into_clause();
        if (intoClause == null) {
            intoTargetList = null;
        } else {
            intoTargetList = visitInto_clause(intoClause);
        }

        NodeList<Expr> usedExprList;
        Restricted_using_clauseContext usingClause = ctx.restricted_using_clause();
        if (usingClause == null) {
            usedExprList = null;
        } else {
            usedExprList = visitRestricted_using_clause(usingClause);
        }

        int level = symbolStack.getCurrentScope().level + 1;

        StmtExecImme ret =
                new StmtExecImme(
                        ctx, level, dynSql, intoTargetList, usedExprList, getSqlSerialNo());
        if (dynSql instanceof ExprStr
                && !patternExecutePrepared.matcher(((ExprStr) dynSql).val).find()) {
            // only when it is a fixed string, and not EXECUTE of a statement prepared by name
            addToSqlUses(ret);
        }
        return ret;
    }

    @Override
    public NodeList<Expr> visitRestricted_using_clause(Restricted_using_clauseContext ctx) {

        NodeList<Expr> ret = new NodeList<>();

        for (Restricted_using_elementContext c : ctx.restricted_using_element()) {
            ret.addNode(visitExpression(c.expression()));
        }

        return ret;
    }

    @Override
    public NodeList<Expr> visitInto_clause(Into_clauseContext ctx) {

        NodeList<Expr> ret = new NodeList<>();

        ExprId record = null;
        for (Assign_targetContext c : ctx.assign_target()) {
            Expr e = visitAssign_target(c);
            if (e instanceof ExprId && ((ExprId) e).decl.type() instanceof TypeRecord) {
                record = ((ExprId) e);
            }

            ret.addNode(e);
        }

        if (record != null) {

            if (ret.nodes.size() > 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s087
                        "record " + record.name + " must be the only target in the INTO clause");
            }

            // code rewrite: list the fields instead of the single record variable
            ret.nodes.clear();
            ParserRuleContext rctx = record.ctx;
            TypeRecord tyRec = (TypeRecord) record.decl.type();

            for (Misc.Pair<String, Type> col : tyRec.selectList) {
                ret.addNode(new ExprField(rctx, record, col.e1));
            }
        }

        return ret;
    }

    @Override
    public NodeList<Expr> visitFunction_argument(Function_argumentContext ctx) {

        if (ctx == null) {
            return EMPTY_ARGS;
        }

        NodeList<Expr> ret = new NodeList<>();
        for (ArgumentContext c : ctx.argument()) {
            ret.addNode(visitExpression(c.expression()));
        }

        return ret;
    }

    @Override
    public ExHandler visitException_handler(Exception_handlerContext ctx) {

        ParserRuleContext others = null;

        List<ExName> exceptions = new ArrayList<>();
        for (Exception_nameContext c : ctx.exception_name()) {
            if ("OTHERS".equals(c.getText().toUpperCase(Locale.ROOT))) {
                others = c;
                exceptions.add(new ExName(c, "OTHERS"));
            } else {
                exceptions.add(visitException_name(c));
            }
        }

        if (others != null && ctx.exception_name().size() > 1) {
            throw new SemanticError(
                    Misc.getLineColumnOf(others), // s049
                    "OTHERS may not be combined with another exception using OR");
        }

        exHandlerDepth++;
        NodeList<Stmt> stmts = visitSeq_of_statements(ctx.seq_of_statements());
        exHandlerDepth--;

        return new ExHandler(ctx, exceptions, stmts, exHandlerDepth + 1);
    }

    // --------------------------------------------------------
    // Private Static
    // --------------------------------------------------------

    private static final int CREATE_SP = 1;
    private static final int CREATE_PKG_SPEC = 2;
    private static final int CREATE_PKG_BODY = 3;

    private static String regexId =
            "^[A-Za-z_\uAC00-\uD7A3][A-Za-z_0-9\uAC00-\uD7A3]*$"; // \uAC00-\uD7A3: Korean
    private static Pattern patternId = Pattern.compile(regexId);

    private static final String regexBlockComment = "/\\*.*?\\*/"; // /* ... */, including a hint
    private static final String regexLineComment =
            "(?:--|//)[^\\n]*(?:\\n|$)"; // -- or // to the end of the line

    private static final Pattern patternExecutePrepared =
            Pattern.compile(
                    "^(?:\\s++|"
                            + regexBlockComment
                            + "|"
                            + regexLineComment
                            + ")*+"
                            + "execute\\b",
                    Pattern.CASE_INSENSITIVE | Pattern.DOTALL);

    private static final int ID_LEN_MAX = 222; // see User Manual

    private static final BigInteger UINT_LITERAL_MAX =
            new BigInteger("99999999999999999999999999999999999999");
    private static final BigInteger BIGINT_MAX = new BigInteger("9223372036854775807");
    private static final BigInteger BIGINT_MIN = new BigInteger("-9223372036854775808");
    private static final BigInteger INT_MAX = new BigInteger("2147483647");
    private static final BigInteger INT_MIN = new BigInteger("-2147483648");

    private static final String SYMBOL_TABLE_TOP = "%predefined";
    private static final NodeList<DeclParam> EMPTY_PARAMS = new NodeList<>();
    private static final NodeList<DeclParamIn> EMPTY_CURSOR_PARAMS = new NodeList<>();
    private static final NodeList<Expr> EMPTY_ARGS = new NodeList<>();

    private static boolean isRecordId(ExprId id) {
        return (id != null && id.decl.type().idx == Type.IDX_RECORD);
    }

    private static boolean isCursor(ExprId id, boolean excludeRefCursor) {

        DeclId decl = id.decl;

        if (decl instanceof DeclCursor) {
            return true;
        }

        if (excludeRefCursor) {
            return false;
        }

        return ((decl instanceof DeclVar || decl instanceof DeclParam)
                && ((DeclIdTypeDeclared) decl).typeSpec().type == Type.SYS_REFCURSOR);
    }

    // NOTE: never changing after the initilization during the ParseTreeConverter class
    // initialization
    private static final Map<String, Type> nameToType = new HashMap<>();

    static {
        // NOTE: CHAR, VARCHAR, NUMERIC, and their aliases are not in this map

        nameToType.put("BOOLEAN", Type.BOOLEAN);

        nameToType.put("SHORT", Type.SHORT);
        nameToType.put("SMALLINT", Type.SHORT);

        nameToType.put("INT", Type.INT);
        nameToType.put("INTEGER", Type.INT);

        nameToType.put("BIGINT", Type.BIGINT);

        nameToType.put("FLOAT", Type.FLOAT);
        nameToType.put("REAL", Type.FLOAT);

        nameToType.put("DOUBLE", Type.DOUBLE);
        nameToType.put("DOUBLE PRECISION", Type.DOUBLE);

        nameToType.put("DATE", Type.DATE);

        nameToType.put("TIME", Type.TIME);

        nameToType.put("DATETIME", Type.DATETIME);

        nameToType.put("TIMESTAMP", Type.TIMESTAMP);

        nameToType.put("SYS_REFCURSOR", Type.SYS_REFCURSOR);
    }

    private static String unquoteStr(String val) {
        val = val.substring(1, val.length() - 1); // strip enclosing '
        return val.replace("''", "'");
    }

    private static final int TYPE_VISIT_NORMAL = 0;
    private static final int TYPE_VISIT_PARAM_IN = 1; // IN parameter (and cursor parameter)
    private static final int TYPE_VISIT_PARAM_OUT = 2; // OUT or IN OUT parameter
    private static final int TYPE_VISIT_RETURN = 3;

    // --------------------------------------------------------
    // Private
    // --------------------------------------------------------
    //

    private final Set<String> referencedClasses;
    // target class and method of each direct call, as "<class>.<method>". There is no
    // overloading (unique_name is the catalog's primary key), so the pair identifies the method.
    private final Set<String> referencedMethods;

    private int topLevelStmt;

    private int sqlDataAccess;

    private InstanceStore iStore;
    private int typeVisitMode = TYPE_VISIT_NORMAL;

    private static class UseAndDeclLevel {
        ParserRuleContext use;
        int declLevel;

        UseAndDeclLevel(ParserRuleContext use, int declLevel) {
            this.use = use;
            this.declLevel = declLevel;
        }
    }

    private Map<String, UseAndDeclLevel> idUsedInCurrentDeclPart;

    private final LinkedHashMap<AstNode, ServerAPI.Question> semanticQuestions =
            new LinkedHashMap<>();

    // lines before the code of the user, subtracted from a line written in a message
    private final int lineOffset;

    // correlation names of a trigger given by the request, in upper case
    private final Set<String> correlationNames = new HashSet<>();
    // fields of the correlation names that are read, keyed by "NAME.FIELD"
    private final LinkedHashMap<String, CompileResponse.CorrelationUse> correlationUses =
            new LinkedHashMap<>();

    private static boolean isCorrelationName(Decl decl) {
        return decl instanceof DeclVar && ((DeclVar) decl).isCorrelationName;
    }

    // prefix the engine puts on the record of a correlation name, such as __TRSP_OBJ
    private static final String CORRELATION_RECORD_PREFIX = "__TRSP_";
    // prefix of the name the compiler keeps the record under, such as :OBJ.
    // Misc.getJavaName() gives its name in the Java code
    private static final String CORRELATION_SYMBOL_PREFIX = ":";

    // The engine gives a line offset only for the procedure of a trigger block.
    private boolean isTriggerBlock() {
        return lineOffset > 0;
    }

    // :NAME.FIELD reads a field of the correlation name NAME of a trigger. The bare NAME is
    // an ordinary name. A colon on another name is refused, as Oracle does.
    private ExprField visitCorrelationField(String name, String field, ParserRuleContext ctx) {
        if (!isTriggerBlock()) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx),
                    "A correlation name :" + name + " can appear only in a trigger block");
        }

        ExprId record;
        try {
            record = visitNonFuncIdentifier(CORRELATION_SYMBOL_PREFIX + name, ctx);
        } catch (UndeclaredId e) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx),
                    ":" + name + " is not a correlation name of this trigger");
        }
        noteCorrelationField(record, field);
        return new ExprField(ctx, record, field);
    }

    // A trigger block that writes NEW.QTY for a correlation name is told to write :NEW.QTY.
    // The names are known only when the block is checked, which comes first.
    private UndeclaredId hintColonForm(UndeclaredId e, String record, String field) {
        if (!correlationNames.contains(record)) {
            return e;
        }
        return new UndeclaredId(
                e.line,
                e.column,
                e.getMessage() + "(hint: do you mean a correlation name :" + record + "?)");
    }

    private void noteCorrelationField(ExprId record, String field) {
        if (isCorrelationName(record.decl)) {
            String n = record.decl.name.substring(CORRELATION_SYMBOL_PREFIX.length());
            correlationUses.putIfAbsent(
                    n + "." + field, new CompileResponse.CorrelationUse(n, field));
        }
    }

    private StmtLoop.LoopOptimizables loopOptimizables = null;
    private Set<SqlUse> sqlUsesOfTopLevelRoutine = null;
    private Stack<StmtLoop.LoopOptimizables> routineLoopOptimizablesStack = new Stack<>();

    private String unitName;

    private int exHandlerDepth;

    private boolean connectionRequired = false;
    private boolean parallelEnabled = false;
    private boolean isPkgInitUnderParallelEnable = false;
    private boolean visitingPkgInitCodeUnderParallelEnable = false;

    private boolean controlFlowBlocked;

    private boolean previsiting;
    private int routineDefNestLevel;
    private int sqlSerialNo;

    private int getSqlSerialNo() {
        return sqlSerialNo++;
    }

    private void setConnectionRequired(ParserRuleContext ctx) {
        rejectIfParallelEnabled(ctx);
        connectionRequired = true;
    }

    // A direct call does not require a connection, but it still calls the server at run time
    // (execute authorization check, change of the execution rights), so it is rejected as well.
    private void rejectIfParallelEnabled(ParserRuleContext ctx) {
        if (parallelEnabled) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx),
                    getDescOfCodeUnderParallelEnable()
                            + " cannot use a feature that calls DB server");
        }
    }

    // A call to a global procedure/function calls DB server whether it is a direct call or not
    // (see rejectIfParallelEnabled), but it is found to be one or the other only after the
    // server answers the semantic questions, when the visit of the routine containing it is
    // over. So, remember the restriction where the call is.
    private final Map<AstNode, String> parallelRestrictedCalls = new HashMap<>();

    private void rememberParallelRestriction(AstNode globalCall) {
        if (parallelEnabled) {
            parallelRestrictedCalls.put(globalCall, getDescOfCodeUnderParallelEnable());
        }
    }

    private void rejectIfParallelRestricted(AstNode globalCall) {
        String restricted = parallelRestrictedCalls.get(globalCall);
        if (restricted != null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(globalCall.ctx),
                    restricted + " cannot use a feature that calls DB server");
        }
    }

    // A routine of the same package is called with a plain Java call, which the restrictions on
    // the server-side SQL do not see. So, allow only the PARALLEL_ENABLE ones, whose bodies are
    // checked against the same restrictions. Local routines are checked as part of the routine
    // enclosing them.
    private void rejectNonParallelPkgRoutineIfParallelEnabled(
            ParserRuleContext ctx, DeclRoutine decl) {
        if (parallelEnabled
                && topLevelStmt != CREATE_SP
                && decl.scope.level == SymbolStack.LEVEL_MAIN + 1
                && (decl.directive & DeclRoutine.DIRECTIVE_PARALLEL_ENABLE) == 0) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s444
                    getDescOfCodeUnderParallelEnable()
                            + " can call only local routines and PARALLEL_ENABLE functions in the same package");
        }
    }

    private String getDescOfCodeUnderParallelEnable() {
        return visitingPkgInitCodeUnderParallelEnable
                ? "the initialization of a package having PARALLEL_ENABLE functions" // s446
                : "Stored functions declared with PARALLEL_ENABLE";
    }

    // the package initialization code is visited: see isPkgInitUnderParallelEnable
    private void enterPkgInit() {
        assert topLevelStmt != CREATE_SP;
        assert !parallelEnabled;
        assert !visitingPkgInitCodeUnderParallelEnable;

        if (isPkgInitUnderParallelEnable) {
            parallelEnabled = true;
            visitingPkgInitCodeUnderParallelEnable = true;
        }
    }

    private void exitPkgInit() {
        assert topLevelStmt != CREATE_SP;
        assert parallelEnabled == isPkgInitUnderParallelEnable;
        assert visitingPkgInitCodeUnderParallelEnable == isPkgInitUnderParallelEnable;

        parallelEnabled = false;
        visitingPkgInitCodeUnderParallelEnable = false;
    }

    private void checkRedefinitionOfUsedName(String name, ParserRuleContext declCtx) {

        assert idUsedInCurrentDeclPart != null;
        UseAndDeclLevel forwardRef = idUsedInCurrentDeclPart.get(name);
        // a use of a declaration at the current level is not a forward reference: it is a use, in
        // a routine body, of a package spec item which this declaration gives the body of
        if (forwardRef != null && forwardRef.declLevel < symbolStack.getCurrentScope().level) {
            int[] pos = Misc.getLineColumnOf(forwardRef.use);
            throw new SemanticError(
                    Misc.getLineColumnOf(declCtx), // s068
                    String.format(
                            "name %s has already been used at line %d and column %d in the same declaration block",
                            name, pos[0] - lineOffset, pos[1]));
        }
    }

    private ExprId visitNonFuncIdentifier(IdentifierContext ctx) {
        return visitNonFuncIdentifier(Misc.getNormalizedText(ctx), ctx);
    }

    private ExprId visitNonFuncIdentifier(String name, ParserRuleContext ctx) {
        return visitNonFuncIdentifier(name, ctx, true);
    }

    private ExprId visitNonFuncIdentifier(
            String name, ParserRuleContext ctx, boolean throwIfNotFound) {
        ExprId ret;
        Decl decl = symbolStack.getDeclForIdExpr(name);
        if (decl == null) {
            ret = null; // no such id at all
        } else if (decl instanceof DeclId) {
            Scope scope = symbolStack.getCurrentScope();

            if (idUsedInCurrentDeclPart != null && decl.scope.level < scope.level) {
                idUsedInCurrentDeclPart.put(name, new UseAndDeclLevel(ctx, decl.scope.level));
            }

            return new ExprId(ctx, name, scope, (DeclId) decl);
        } else if (decl instanceof DeclFunc) {
            ret = null; // the name represents a function in its scope
        } else {
            throw new RuntimeException("unreachable");
        }

        if (ret == null && throwIfNotFound) {
            throw new UndeclaredId(Misc.getLineColumnOf(ctx), "undeclared id " + name);
        } else {
            return ret;
        }
    }

    private Decl previsitConstant_decl(Constant_declContext ctx) {

        // transient code. TODO: remove this ban when implementing package constant
        if (topLevelStmt != CREATE_SP
                && symbolStack.getCurrentScope().level == SymbolStack.LEVEL_MAIN + 1) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), "declaring a package constant is not supported yet");
        }

        if (ctx.COMMENT() != null) {
            if (topLevelStmt != CREATE_PKG_SPEC
                    || symbolStack.getCurrentScope().level != SymbolStack.LEVEL_MAIN + 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s100
                        "only package spec items can have a comment");
            }
        }

        previsiting = true;

        String name = Misc.getNormalizedText(ctx.identifier());
        TypeSpec ty = (TypeSpec) visit(ctx.type_spec());

        String comment = null;
        if (ctx.COMMENT() != null) {
            comment = Misc.peelCharString(ctx.CHAR_STRING().getText());
        }

        DeclConst ret = new DeclConst(ctx, name, comment, ty, ctx.NOT() != null, null);
        symbolStack.putDecl(name, ret);

        checkRedefinitionOfUsedName(name, ctx);

        previsiting = false; // TODO do this in finally

        return ret;
    }

    // The engine declares the record of :OBJ as __TRSP_OBJ among the declarations of the
    // procedure of a trigger block. The compiler keeps it under the name :OBJ instead. No PL/CSQL
    // name has a colon, so a name written without one does not resolve to the record.
    private String getVarDeclName(Variable_declContext ctx) {
        String name = Misc.getNormalizedText(ctx.identifier());
        if (isTriggerBlock()
                && symbolStack.getCurrentScope().level == SymbolStack.LEVEL_MAIN + 1
                && name.startsWith(CORRELATION_RECORD_PREFIX)) {
            return CORRELATION_SYMBOL_PREFIX + name.substring(CORRELATION_RECORD_PREFIX.length());
        }
        return name;
    }

    private Decl previsitVariable_decl(Variable_declContext ctx) {

        // transient code. TODO: remove this ban when implementing package variable
        if (topLevelStmt != CREATE_SP
                && symbolStack.getCurrentScope().level == SymbolStack.LEVEL_MAIN + 1) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), "declaring a package variable is not supported yet");
        }

        if (ctx.COMMENT() != null) {
            if (topLevelStmt != CREATE_PKG_SPEC
                    || symbolStack.getCurrentScope().level != SymbolStack.LEVEL_MAIN + 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s101
                        "only package spec items can have a comment");
            }
        }

        previsiting = true;

        String name = getVarDeclName(ctx);
        TypeSpec ty = (TypeSpec) visit(ctx.type_spec());

        String comment = null;
        if (ctx.COMMENT() != null) {
            comment = Misc.peelCharString(ctx.CHAR_STRING().getText());
        }

        DeclVar ret = new DeclVar(ctx, name, comment, ty, ctx.NOT() != null, null);
        if (name.startsWith(CORRELATION_SYMBOL_PREFIX)) {
            ret.isCorrelationName =
                    correlationNames.contains(name.substring(CORRELATION_SYMBOL_PREFIX.length()));
        }
        symbolStack.putDecl(name, ret);

        checkRedefinitionOfUsedName(name, ctx);

        previsiting = false; // TODO do this in finally

        return ret;
    }

    // return the declaration to hide until its visit, or null if it is the body of a cursor
    // declared in the package spec, which must stay visible as the spec one
    private Decl previsitCursor_decl(Cursor_declContext ctx) {

        // transient code. TODO: remove this ban when implementing package cursor
        if (topLevelStmt != CREATE_SP
                && symbolStack.getCurrentScope().level == SymbolStack.LEVEL_MAIN + 1) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), "declaring a package cursor is not supported yet");
        }

        if (ctx.COMMENT() != null) {
            if (topLevelStmt != CREATE_PKG_SPEC
                    || symbolStack.getCurrentScope().level != SymbolStack.LEVEL_MAIN + 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s102
                        "only package spec items can have a comment");
            }
        }

        setConnectionRequired(ctx);

        previsiting = true;

        TypeSpec recordTypeSpec = null;
        StaticSql staticSql = null;

        String name = Misc.getNormalizedText(ctx.identifier());
        symbolStack.pushSymbolTable("cursor_decl", null);
        NodeList<DeclParamIn> paramList = visitCursor_parameter_list(ctx.cursor_parameter_list());
        if (ctx.static_sql() != null) {
            SqlSemantics sws = getSqlSemanticsFromServer(ctx.static_sql());
            assert sws != null;
            assert sws.kind == ServerConstants.CUBRID_STMT_SELECT; // by syntax
            if (sws.intoTargetStrs != null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.static_sql()), // s015
                        "SQL in a cursor definition may not have an INTO clause");
            }
            staticSql = checkAndConvertStaticSql(true, sws, ctx.static_sql());
            TypeRecord ty = TypeRecord.getInstance(iStore, name, staticSql.selectList);
            recordTypeSpec = new TypeSpec(ctx.static_sql(), ty); // derived from the static sql
        } else {
            assert ctx.type_spec() != null; // by syntax

            recordTypeSpec = (TypeSpec) visit(ctx.type_spec());
            if (recordTypeSpec.type.idx != Type.IDX_RECORD) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.type_spec()), // s098
                        "cursor's return type must be a record type");
            }
        }
        symbolStack.popSymbolTable();
        checkRedefinitionOfUsedName(name, ctx);

        String comment = null;
        if (ctx.COMMENT() != null) {
            comment = Misc.peelCharString(ctx.CHAR_STRING().getText());
        }

        DeclCursor ret = new DeclCursor(ctx, name, comment, paramList, recordTypeSpec, staticSql);
        boolean givesBody = ret.givesBodyOf(symbolStack.getPrevisitedDecl(name));
        symbolStack.putDecl(name, ret);

        previsiting = false; // TODO do this in finally

        return givesBody ? null : ret;
    }

    private void previsitRoutine_decl(Routine_declContext ctx) {

        if (topLevelStmt == CREATE_PKG_SPEC && ctx.body() != null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx.body()), // s104
                    "procedure/function body cannot be given in package declarations");
        }

        int DECL_TOP_LEVEL;
        if (topLevelStmt == CREATE_SP) {
            DECL_TOP_LEVEL = SymbolStack.LEVEL_MAIN;
        } else {
            DECL_TOP_LEVEL = SymbolStack.LEVEL_MAIN + 1;
        }

        int scopeLevel = symbolStack.getCurrentScope().level;

        StmtLoop.LoopOptimizables routineLoopOptimizables = new StmtLoop.LoopOptimizables();
        routineLoopOptimizablesStack.push(routineLoopOptimizables);
        if (routineLoopOptimizablesStack.size() == 1) {
            assert scopeLevel == DECL_TOP_LEVEL;
            sqlUsesOfTopLevelRoutine = new HashSet<>();
        } else {
            assert scopeLevel > DECL_TOP_LEVEL;
        }

        previsiting = true;
        try {

            String name = Misc.getNormalizedText(ctx.routine_header().uniq_name().name);

            boolean isPublic = false;
            if (scopeLevel > DECL_TOP_LEVEL) {

                // local procedure/function

                if (ctx.body() == null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s116
                            "local procedures and functions must have a body");
                }
                if (ctx.LANGUAGE() != null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.LANGUAGE()), // s083
                            "illegal keywords LANGUAGE PLCSQL for a local procedure/function");
                }
                if (!ctx.routine_header().authid_spec().isEmpty()) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.routine_header().authid_spec().get(0)), // s084
                            "illegal keyword AUTHID for a local procedure/function");
                }
                if (!ctx.routine_header().parallel_enable_spec().isEmpty()) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(
                                    ctx.routine_header().parallel_enable_spec().get(0)), // s440
                            "illegal keyword PARALLEL_ENABLE for a local procedure/function");
                }
                if (ctx.routine_header().uniq_name().owner != null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.routine_header().uniq_name().owner), // s085
                            "owner specification is not allowed for local procedures/functions");
                }
                if (ctx.COMMENT() != null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.COMMENT()), // s103
                            "comment is not allowed for local procedures/functions");
                }
            } else {

                assert scopeLevel == DECL_TOP_LEVEL;

                if (ctx.body() == null && topLevelStmt != CREATE_PKG_SPEC) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s117
                            "procedures and functions not in a package specification must have a body");
                }

                // The option list accepts the specifications in any order and any number, so
                // reject repetitions here. A local routine does not need these two checks: it
                // rejects AUTHID and PARALLEL_ENABLE outright above.
                if (ctx.routine_header().authid_spec().size() > 1) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.routine_header().authid_spec().get(1)), // s441
                            "AUTHID is specified more than once");
                }
                if (ctx.routine_header().parallel_enable_spec().size() > 1) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(
                                    ctx.routine_header().parallel_enable_spec().get(1)), // s443
                            "PARALLEL_ENABLE is specified more than once");
                }

                // Invoker's rights are not supported yet, as the server refuses them to a standalone
                // routine (ER_SP_INVOKERS_RIGHTS_NOT_SUPPORTED): a direct call of a package routine runs
                // with the rights of its owner, while a call in SQL would run with those of the caller.
                if (topLevelStmt != CREATE_SP
                        && !ctx.routine_header().authid_spec().isEmpty()
                        && ctx.routine_header().authid_spec(0).authid_caller() != null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.routine_header().authid_spec(0)), // s447
                            "invoker's rights (AUTHID CALLER or AUTHID CURRENT_USER) are not supported yet");
                }

                if (ctx.routine_header().uniq_name().owner != null) {
                    String owner = Misc.getNormalizedText(ctx.routine_header().uniq_name().owner);
                    assert owner.equals(unitOwner);
                }

                if (topLevelStmt == CREATE_SP) {
                    unitName = name;
                }

                isPublic = (topLevelStmt == CREATE_SP || topLevelStmt == CREATE_PKG_SPEC);

                if (!ctx.routine_header().parallel_enable_spec().isEmpty()
                        && ctx.routine_header().PROCEDURE() != null) {
                    // CREATE PROCEDURE rejects it in its syntax, but package procedures reach here
                    throw new SemanticError(
                            Misc.getLineColumnOf(
                                    ctx.routine_header().parallel_enable_spec().get(0)), // s445
                            "PARALLEL_ENABLE can be specified only for functions");
                }
            }

            // DETERMINISTIC is allowed for a local routine as well, so check its repetition for
            // both
            if (ctx.routine_header().deterministic_spec().size() > 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(
                                ctx.routine_header().deterministic_spec().get(1)), // s442
                        "DETERMINISTIC is specified more than once");
            }

            // push a temporary symbol table, in order not to corrupt the current symbol table with
            // the parameters
            symbolStack.pushSymbolTable("temp", null);
            NodeList<DeclParam> paramList =
                    visitParameter_list(ctx.routine_header().parameter_list());
            symbolStack.popSymbolTable();

            int directive = 0;
            {
                // authid
                if (!ctx.routine_header().authid_spec().isEmpty()
                        && ctx.routine_header().authid_spec(0).authid_caller() != null) {
                    directive |= DeclRoutine.DIRECTIVE_AUTHID_CALLER;
                }
                // deterministic or not
                if (!ctx.routine_header().deterministic_spec().isEmpty()
                        && ctx.routine_header().deterministic_spec(0).NOT() == null) {
                    directive |= DeclRoutine.DIRECTIVE_DETERMINISTIC;
                }
                // parallel enabled or not
                if (!ctx.routine_header().parallel_enable_spec().isEmpty()) {
                    directive |= DeclRoutine.DIRECTIVE_PARALLEL_ENABLE;
                }
            }

            String comment = null;
            if (ctx.COMMENT() != null) {
                comment = Misc.peelCharString(ctx.CHAR_STRING().getText());
            }

            if (ctx.routine_header().PROCEDURE() == null) {
                // function
                if (ctx.routine_header().RETURN() == null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s050
                            "function " + name + " must specify its return type");
                }

                TypeSpec retTypeSpec;
                try {
                    typeVisitMode = TYPE_VISIT_RETURN;
                    retTypeSpec = (TypeSpec) visit(ctx.routine_header().type_spec());
                } finally {
                    typeVisitMode = TYPE_VISIT_NORMAL;
                }

                DeclFunc ret =
                        new DeclFunc(
                                ctx,
                                name,
                                comment,
                                scopeLevel == DECL_TOP_LEVEL ? sqlUsesOfTopLevelRoutine : null,
                                routineLoopOptimizables,
                                isPublic,
                                paramList,
                                directive,
                                retTypeSpec);
                symbolStack.putDecl(name, ret);
            } else {
                // procedure
                if (ctx.routine_header().RETURN() != null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s051
                            "procedure " + name + " may not specify a return type");
                }
                DeclProc ret =
                        new DeclProc(
                                ctx,
                                name,
                                comment,
                                scopeLevel == DECL_TOP_LEVEL ? sqlUsesOfTopLevelRoutine : null,
                                routineLoopOptimizables,
                                isPublic,
                                paramList,
                                directive);
                symbolStack.putDecl(name, ret);
            }

            if (symbolStack.getCurrentScope().level > SymbolStack.LEVEL_MAIN) {
                checkRedefinitionOfUsedName(name, ctx);
            }
        } finally {
            previsiting = false;

            routineLoopOptimizablesStack.pop();
            if (routineLoopOptimizablesStack.isEmpty()) {
                sqlUsesOfTopLevelRoutine = null;
            }
        }
    }

    private Expr visitExpression(ParserRuleContext ctx) {
        if (ctx == null) {
            return null;
        } else {
            return (Expr) visit(ctx);
        }
    }

    private boolean within(ParserRuleContext ctx, Class ctxClass) {
        while (true) {
            ParserRuleContext parent = ctx.getParent();
            if (parent == null) {
                return false;
            }
            if (ctxClass.isAssignableFrom(parent.getClass())) {
                return true;
            }
            ctx = parent;
        }
    }

    private String getColumnNameInSelectList(ColumnInfo ci) {
        String colName = ci.colName;
        assert colName != null;

        Matcher matcher = patternId.matcher(colName);
        return matcher.matches() ? colName : null;
    }

    private Expr getHostExprFromText(String s, ParserRuleContext ctx) {

        String hostExpr = Misc.getNormalizedText(s);
        hostExpr = hostExpr.replaceAll(" ", "");
        if (hostExpr.startsWith(":")) {
            hostExpr = hostExpr.substring(1);
            String[] cs = hostExpr.split("\\.");
            // The server keeps the colon only on :NAME.FIELD. It is read as a correlation field.
            if (cs.length == 2) {
                return visitCorrelationField(cs[0], cs[1], ctx);
            } else {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s440
                        "correlation name (identifier starting with a colon) can appear only in its field look-up");
            }
        }
        String[] split = hostExpr.split("\\.");
        if (split.length == 1) {

            return visitNonFuncIdentifier(hostExpr, ctx); // s408: undeclared id ...

        } else if (split.length == 2) {

            ExprId record;
            try {
                record = visitNonFuncIdentifier(split[0], ctx); // s432: undeclared id ...
            } catch (UndeclaredId e) {
                throw hintColonForm(e, split[0], split[1]);
            }
            if (!isRecordId(record)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s433
                        split[0] + " is not a record");
            }

            return new ExprField(ctx, record, split[1]);

        } else {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s431
                    "invalid form of a host expression " + hostExpr);
        }
    }

    private void setSqlDataAccess(int accessLevel) {

        if (accessLevel > this.sqlDataAccess) {
            this.sqlDataAccess = accessLevel;
        }
    }

    private StaticSql checkAndConvertStaticSql(
            boolean updateSqlDataAccess, SqlSemantics sws, ParserRuleContext ctx) {

        LinkedHashMap<Expr, Type> hostExprs = new LinkedHashMap<>();
        List<Misc.Pair<String, Type>> selectList = null;
        ArrayList<Expr> intoTargetList = null;

        if (updateSqlDataAccess) {
            switch (sws.kind) {
                case ServerConstants.CUBRID_STMT_INSERT:
                case ServerConstants.CUBRID_STMT_UPDATE:
                case ServerConstants.CUBRID_STMT_DELETE:
                case ServerConstants.CUBRID_STMT_TRUNCATE:
                case ServerConstants.CUBRID_STMT_MERGE:
                    setSqlDataAccess(ServerConstants.SP_SQL_TYPE_MODIFIES_SQL_DATA);
                    break;

                case ServerConstants.CUBRID_STMT_SELECT:
                    if (sws.hasTableAccess) {
                        setSqlDataAccess(ServerConstants.SP_SQL_TYPE_READS_SQL_DATA);
                    } else {
                        setSqlDataAccess(ServerConstants.SP_SQL_TYPE_CONTAINS_SQL);
                    }
                    break;

                default:
                    assert (false);
            }
        }

        // check (name-binding) and convert host variables used in the SQL
        if (sws.hostExprs != null) {
            for (PlParamInfo pi : sws.hostExprs) {
                if (pi.name.equals("?")) {
                    // auto parameter
                    if (!DBTypeAdapter.isSupported(pi.type)) {
                        throw new SemanticError(
                                Misc.getLineColumnOf(ctx), // s419
                                "the Static SQL contains a constant value of an unsupported type "
                                        + DBTypeAdapter.getSqlTypeName(pi.type));
                    }

                    ExprAutoParam autoParam = new ExprAutoParam(ctx, pi.value, pi.type);
                    hostExprs.put(
                            autoParam,
                            null); // null: type check is not necessary for auto parameters
                } else {
                    // host variable
                    Expr hostExpr = getHostExprFromText(pi.name, ctx);
                    // TODO: replace the following null with meaningful type information
                    // (type required in the location of this host var) after augmenting server API
                    hostExprs.put(hostExpr, null);
                }
            }
        }

        if (sws.kind == ServerConstants.CUBRID_STMT_SELECT) {

            assert sws.selectList != null;

            // convert select list
            selectList = new ArrayList<>();
            int i = 0;
            for (ColumnInfo ci : sws.selectList) {

                i++;

                String col = getColumnNameInSelectList(ci);
                if (col == null) {
                    // column name cannot be a Java identifier
                    col = "$anonymous" + i;
                } else {
                    col = Misc.getNormalizedText(col);
                }

                // get type of the column
                Type ty;
                if (ci.type == DBType.DB_VARIABLE) {
                    // Maybe, the column contains a host variable

                    ExprId id = visitNonFuncIdentifier(col, ctx, false);
                    if (id == null) {
                        // col is not a host variable, but an expression which has a host variable
                        // as a subexpression (TODO: example?)
                        ty = Type.OBJECT; // unknown some type. best offort to give a type
                    } else {
                        // col is a single identifier, which is almost of no use and stupid
                        DeclId decl = id.decl;
                        if (decl instanceof DeclIdTypeDeclared) {
                            ty = ((DeclIdTypeDeclared) decl).typeSpec().type;
                            if (ty.idx == Type.IDX_RECORD) {
                                throw new SemanticError(
                                        Misc.getLineColumnOf(ctx), // s423
                                        "record " + id.name + " cannot be used in a select list");
                            }
                        } else if (decl instanceof DeclForIter) {
                            ty = Type.INT;
                        } else if (decl instanceof DeclCursor) {
                            throw new SemanticError(
                                    Misc.getLineColumnOf(ctx), // s424
                                    "cursor " + id.name + " cannot be used in a select list");
                        } else {
                            throw new RuntimeException("unreachable");
                        }
                    }

                } else if (DBTypeAdapter.isSupported(ci.type)) {
                    ty = DBTypeAdapter.getDeclType(iStore, ci.type, ci.prec, ci.scale);
                } else {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s426
                            "the SELECT statement contains a column "
                                    + col
                                    + " of an unsupported type "
                                    + DBTypeAdapter.getSqlTypeName(ci.type));
                }
                assert ty != null;

                selectList.add(new Misc.Pair<>(col, ty));
            }

            // check (name-binding) and convert into-variables used in the SQL
            if (sws.intoTargetStrs != null) {

                List<String> intoTargetStrs = sws.intoTargetStrs;

                // check if a single target is an updatable record, and if so, expand it to its
                // fields
                if (intoTargetStrs.size() == 1) {

                    // check if it is a record
                    String s = Misc.getNormalizedText(intoTargetStrs.get(0));
                    if (s.indexOf('.') < 0) {
                        ExprId id = visitNonFuncIdentifier(s, ctx);
                        if (id.decl.type() instanceof TypeRecord) {

                            if (!id.isAssignableTo()) {
                                throw new SemanticError(
                                        Misc.getLineColumnOf(ctx), // s056
                                        id.name + " in the INTO clause is not updatable");
                            }

                            // rebuild the targets with the record's fields
                            intoTargetStrs = new LinkedList<>();
                            TypeRecord tyRec = (TypeRecord) id.decl.type();
                            for (Misc.Pair<String, Type> p : tyRec.selectList) {
                                intoTargetStrs.add(s + '.' + p.e1);
                            }
                        }
                    }
                }

                if (intoTargetStrs.size() != sws.selectList.size()) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s402
                            String.format(
                                    "select list's length(%d) is different from INTO targets' length(%d)",
                                    sws.selectList.size(), intoTargetStrs.size()));
                }

                intoTargetList = new ArrayList<>();
                for (String t : intoTargetStrs) {
                    Expr target = getHostExprFromText(t, ctx); // s409: undeclared id ...
                    assert target instanceof AssignTarget;
                    if (!((AssignTarget) target).isAssignableTo()) {
                        throw new SemanticError(
                                Misc.getLineColumnOf(ctx), // s056
                                ((AssignTarget) target).name()
                                        + " in the INTO clause is not updatable");
                    }
                    intoTargetList.add(target);
                }
            }
        }

        return new StaticSql(ctx, sws.kind, sws.rewritten, hostExprs, selectList, intoTargetList);
    }

    private static final Expr SP_PARAM_DEFAULT_VAL_DUMMY =
            new ExprNull(null); // any compatible value is OK

    private String makeParamList(NodeList<DeclParam> paramList, String name, PlParamInfo[] params) {
        if (params == null) {
            return null;
        }

        int len = params.length;
        for (int i = 0; i < len; i++) {

            if (!DBTypeAdapter.isSupported(params[i].type)) {
                String sqlType = DBTypeAdapter.getSqlTypeName(params[i].type);
                return name + " uses unsupported type " + sqlType + " for parameter " + (i + 1);
            }

            Type paramType = DBTypeAdapter.getValueType(iStore, params[i].type);

            TypeSpec tySpec = TypeSpec.getBogus(iStore, paramType);
            if ((params[i].mode & ServerConstants.SP_PARAM_MODE_OUT) != 0) {
                boolean alsoIn = (params[i].mode & ServerConstants.SP_PARAM_MODE_IN) != 0;
                paramList.nodes.add(new DeclParamOut(null, "p" + i, null, tySpec, alsoIn));
            } else {
                Expr defaultVal = params[i].hasDefault ? SP_PARAM_DEFAULT_VAL_DUMMY : null;
                paramList.nodes.add(
                        new DeclParamIn(
                                null, "p" + i, null, tySpec, params[i].hasDefault, defaultVal));
            }
        }

        return null;
    }

    private int checkArguments(NodeList<Expr> args, NodeList<DeclParam> params) {

        int paramCnt = params.nodes.size();
        if (paramCnt < args.nodes.size()) {
            return -1;
        }

        int i = 0;
        for (Expr arg : args.nodes) {
            DeclParam dp = params.nodes.get(i);

            if (dp instanceof DeclParamOut) {
                if (arg instanceof ExprId && ((ExprId) arg).isAssignableTo()
                        || arg instanceof ExprField
                                && (((ExprField) arg).record).isAssignableTo()) {
                    // OK
                } else {
                    return (i + 1);
                }
            }

            i++;
        }
        while (i < paramCnt) {
            DeclParam dp = params.nodes.get(i);
            if (!dp.hasDefault()) {
                return -1;
            }
            i++;
        }

        return 0;
    }

    private static StaticSqlWithRecordsParser getParser(String sqlText) {
        CharStream in = CharStreams.fromString(sqlText);
        StaticSqlWithRecordsLexer lexer = new StaticSqlWithRecordsLexer(in);
        CommonTokenStream tokens = new CommonTokenStream(lexer);
        return new StaticSqlWithRecordsParser(tokens);
    }

    private static SyntaxErrorIndicator replaceErrorListeners(StaticSqlWithRecordsParser parser) {
        SyntaxErrorIndicator sei = new SyntaxErrorIndicator();
        parser.removeErrorListeners();
        parser.addErrorListener(sei);
        return sei;
    }

    private String rewriteInsertWithFieldsExpansion(
            String sqlText, Record_listContext recordList, Static_sqlContext ctx) {
        int start = recordList.getStart().getStartIndex();
        int end = recordList.getStop().getStopIndex() + 1;

        String[] split = recordList.getText().split(",");
        assert split.length > 0;

        List<String> records = new LinkedList<>();
        List<String> fields = new LinkedList<>();
        for (String s : split) {
            s = Misc.getNormalizedText(s);
            ExprId id = visitNonFuncIdentifier(s, ctx);
            if (!(id.decl.type() instanceof TypeRecord)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s088
                        id.name + " is not a record");
            }

            TypeRecord recTy = (TypeRecord) id.decl.type();

            fields.clear();
            for (Misc.Pair<String, Type> p : recTy.selectList) {
                fields.add(s + "." + p.e1);
            }

            records.add("(" + String.join(", ", fields) + ")");
        }

        return sqlText.substring(0, start) + String.join(", ", records) + sqlText.substring(end);
    }

    private String rewriteUpdateWithFieldsExpansion(
            String sqlText,
            Row_setContext rowSet,
            Table_specContext tableSpec,
            Static_sqlContext ctx) {

        int start = rowSet.getStart().getStartIndex();
        int end = rowSet.getStop().getStopIndex() + 1;

        List<String> fieldsSet = new LinkedList<>();
        String record = Misc.getNormalizedText(rowSet.getStop().getText());
        ExprId id = visitNonFuncIdentifier(record, ctx);
        if (!(id.decl.type() instanceof TypeRecord)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s089
                    id.name + " is not a record");
        }

        TypeRecord recTy = (TypeRecord) id.decl.type();

        String tableSpecText = tableSpec.getText();
        SqlSemantics sws = getSqlSemanticsFromServer("select * from " + tableSpecText, ctx);
        assert sws.kind == ServerConstants.CUBRID_STMT_SELECT;

        if (sws.selectList.size() != recTy.selectList.size()) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s089
                    "the number of fields of the record "
                            + record
                            + " is not equal to the number of columns of the table "
                            + tableSpecText);
        }

        // Type compatibility of each pair of table column and record field is not checked here
        // because
        // table columns can have a type that is not supported in PL/CSQL (for example,
        // TIMESTAMPLTZ), but
        // the SQL can run successfully.
        // If the types are not compatible for a pair, then a run-time error will occur for it.

        Iterator<ColumnInfo> columns = sws.selectList.iterator();
        for (Misc.Pair<String, Type> p : recTy.selectList) {
            ColumnInfo ci = columns.next();
            fieldsSet.add(String.format("%s = %s.%s", ci.colName, record, p.e1));
        }

        return sqlText.substring(0, start) + String.join(", ", fieldsSet) + sqlText.substring(end);
    }

    private String expandRecordIfAny(Static_sqlContext ctx) {

        String sqlText = ctx.getText();
        String lowercased = sqlText.toLowerCase(Locale.ROOT);

        if (lowercased.indexOf("insert") == 0
                || lowercased.indexOf("replace") == 0
                || lowercased.indexOf("update") == 0) {

            StaticSqlWithRecordsParser parser;
            SyntaxErrorIndicator sei;

            if (lowercased.indexOf("insert") == 0 || lowercased.indexOf("replace") == 0) {

                parser = getParser(sqlText);
                sei = replaceErrorListeners(parser);

                Stmt_w_record_valuesContext tree =
                        (Stmt_w_record_valuesContext) parser.stmt_w_record_values();
                if (!sei.hasError) {
                    // (INSERT|REPLACE) ... VALUES r1, r2, ..., rn ...
                    return rewriteInsertWithFieldsExpansion(sqlText, tree.record_list(), ctx);
                }
            }

            parser = getParser(sqlText);
            sei = replaceErrorListeners(parser);

            Stmt_w_record_setContext tree = (Stmt_w_record_setContext) parser.stmt_w_record_set();
            if (!sei.hasError) {
                // (UPDATE|INSERT|REPLACE) ... table SET ROW = r ...
                return rewriteUpdateWithFieldsExpansion(
                        sqlText, tree.row_set(), tree.table_spec(), ctx);
            }
        }

        return sqlText;
    }

    private SqlSemantics getSqlSemanticsFromServer(Static_sqlContext ctx) {

        List<TerminalNode> bindParamTokens = ctx.SS_BIND_PARAM();
        if (bindParamTokens != null && bindParamTokens.size() > 0) {
            TerminalNode token = bindParamTokens.get(0);
            throw new SemanticError(
                    Misc.getLineColumnOf(token),
                    "Static SQL statements cannot have a bind parameter");
        }

        String text = expandRecordIfAny(ctx);
        return getSqlSemanticsFromServer(text, ctx);
    }

    private SqlSemantics getSqlSemanticsFromServer(String text, ParserRuleContext ctx) {

        // server interaction may take a long time
        List<SqlSemantics> sqlSemantics = ServerAPI.getSqlSemantics(Arrays.asList(text));
        assert sqlSemantics.size() == 1;

        SqlSemantics ss = sqlSemantics.get(0);
        if (ss.errCode != 0) {
            throw new SemanticError(Misc.getLineColumnOf(ctx), ss.errMsg); // s435
        }

        if (ss.dependencies != null) {
            dependencies.addAll(ss.dependencies);
        }

        return ss;
    }

    private static class SyntaxErrorIndicator extends BaseErrorListener {

        boolean hasError;
        String errMsg;

        @Override
        public void syntaxError(
                Recognizer<?, ?> recognizer,
                Object offendingSymbol,
                int line,
                int charPositionInLine,
                String msg,
                RecognitionException e) {

            this.hasError = true;
            this.errMsg = msg;
        }
    }

    private void previsitDeclarations(Iterable<Declare_specContext> declSpecs) {

        // Scan the declarations for the procedures and functions (routines)
        // in order for the effect of their forward declarations.
        // Variables and constants are also scanned to support their %type appearing in the
        // parameter and/or return types of the routines.
        // The declarations are put to the current symbol table. Those other than routines are
        // hidden after the previsit until their visits

        List<Decl> toHide = new ArrayList<>();
        for (Declare_specContext ds : declSpecs) {

            ParserRuleContext d;

            d = ds.constant_decl();
            if (d != null) {
                // case of constant_decl
                toHide.add(previsitConstant_decl((Constant_declContext) d));
            } else if ((d = ds.variable_decl()) != null) {
                // case of variable_decl
                toHide.add(previsitVariable_decl((Variable_declContext) d));
            } else if ((d = ds.cursor_decl()) != null) {
                // case of cursor_decl
                Decl cursor = previsitCursor_decl((Cursor_declContext) d);
                if (cursor != null) {
                    toHide.add(cursor);
                }
            } else if ((d = ds.routine_decl()) != null) {
                // case of routine_decl
                previsitRoutine_decl((Routine_declContext) d);
            }
        }

        for (Decl d : toHide) {
            d.hidden = true;
        }
    }

    private void addToSqlUses(SqlUse node) {

        if (routineLoopOptimizablesStack.isEmpty()) {
            // if not within a routine definition, just return
            return;
        }

        if (routineDefNestLevel > 1 && !node.usingRef()) {
            // this sql-using construct resides in a routine definition, in which case
            // it must use reference of Statement regardless of its default setting of usingRef
            // because, otherwise Javac compile error occurs
            node.setToUseRef();
        }

        if (loopOptimizables != null) {
            loopOptimizables.sqlUses.add(node);
        }

        StmtLoop.LoopOptimizables routineLoopOptimizables = routineLoopOptimizablesStack.peek();
        routineLoopOptimizables.sqlUses.add(node);

        sqlUsesOfTopLevelRoutine.add(node);
    }

    private void addToLocalRoutineCalls(LocalRoutineCall node) {

        if (routineLoopOptimizablesStack.isEmpty()) {
            // if not within a routine definition, just return
            return;
        }

        if (loopOptimizables != null) {
            loopOptimizables.localRoutineCalls.add(node);
        }

        StmtLoop.LoopOptimizables routineLoopOptimizables = routineLoopOptimizablesStack.peek();
        routineLoopOptimizables.localRoutineCalls.add(node);
    }
}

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
import com.cubrid.jsp.data.CompileInfo;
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
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import org.antlr.v4.runtime.*;
import org.antlr.v4.runtime.tree.*;

// parse tree --> AST converter
public class ParseTreeConverter extends PlcParserBaseVisitor<AstNode> {

    public final SymbolStack symbolStack = new SymbolStack();
    public final Set<Dependency> dependenciesOfStaticSql = new HashSet<>();
    public int dataAccessLevel = ServerConstants.SP_SQL_TYPE_NO_SQL;

    public ParseTreeConverter(
            InstanceStore iStore,
            String spOwner,
            String compileSeqNo,
            int lineOffset,
            List<String> correlationNames) {
        this.iStore = iStore;
        this.spOwner = Misc.getNormalizedText(spOwner);
        this.compileSeqNo = compileSeqNo;
        this.lineOffset = lineOffset;
        for (String n : correlationNames) {
            this.correlationNames.add(Misc.getNormalizedText(n));
        }
        this.sqlSerialNo = 1;
    }

    public List<CompileInfo.CorrelationUse> getCorrelationUses() {
        return new ArrayList<>(correlationUses.values());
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

                gpc.decl = new DeclProc(null, ps.name, null, paramList);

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

                if (!DBTypeAdapter.isSupported(fs.retType.type)) {
                    String sqlType = DBTypeAdapter.getSqlTypeName(fs.retType.type);
                    throw new SemanticError( // s418
                            Misc.getLineColumnOf(node.ctx),
                            "the function uses unsupported type "
                                    + sqlType
                                    + " as its return type");
                }

                if (fs.retType.type == com.cubrid.jsp.data.DBType.DB_RESULTSET) {
                    throw new SemanticError( // s438
                            Misc.getLineColumnOf(node.ctx),
                            "a function that returns a query result set cannot be called from PL/CSQL."
                                    + " Use JDBC CallableStatement to call it");
                }

                Type retType = DBTypeAdapter.getValueType(iStore, fs.retType.type);

                gfc.decl =
                        new DeclFunc(
                                null, fs.name, null, paramList, TypeSpec.getBogus(iStore, retType));

            } else if (q instanceof ServerAPI.SerialOrNot) {

                assert node instanceof ExprSerialVal;
                ((ExprSerialVal) node).verified = true;
            } else if (q instanceof ServerAPI.ColumnType) {
                ServerAPI.ColumnType ct = (ServerAPI.ColumnType) q;

                if (!DBTypeAdapter.isSupported(ct.colType.type)) {
                    String sqlType = DBTypeAdapter.getSqlTypeName(ct.colType.type);
                    throw new SemanticError( // s410
                            Misc.getLineColumnOf(node.ctx),
                            "the table column "
                                    + ct.table
                                    + "."
                                    + ct.column
                                    + " has an unsupported type "
                                    + sqlType);
                }

                assert node instanceof TypeSpecPercent;
                TypeSpecPercent tsp = (TypeSpecPercent) node;
                if (tsp.typeVisitMode == TYPE_VISIT_NORMAL
                        || (ct.colType.type == DBType.DB_NUMERIC
                                && (tsp.typeVisitMode == TYPE_VISIT_PARAM_OUT
                                        || tsp.typeVisitMode == TYPE_VISIT_RETURN))) {
                    tsp.type =
                            DBTypeAdapter.getDeclType(
                                    iStore, ct.colType.type, ct.colType.prec, ct.colType.scale);
                } else {
                    // Visiting a parameter type or return type.
                    // Ignore specified precision and scale.
                    tsp.type = DBTypeAdapter.getValueType(iStore, ct.colType.type);
                }
            } else {
                assert false : "unreachable";
            }
        }
    }

    @Override
    public AstNode visitSql_script(Sql_scriptContext ctx) {

        AstNode ret = visitCreate_routine(ctx.create_routine());

        assert symbolStack.getSize() == 2;
        assert EMPTY_PARAMS.nodes.size() == 0;
        assert EMPTY_ARGS.nodes.size() == 0;

        return ret;
    }

    @Override
    public Unit visitCreate_routine(Create_routineContext ctx) {
        previsitRoutine_definition(ctx.routine_definition(), null);
        DeclRoutine decl = visitRoutine_definition(ctx.routine_definition());
        return new Unit(ctx, connectionRequired, decl, spOwner, compileSeqNo);
    }

    @Override
    public NodeList<DeclParam> visitParameter_list(Parameter_listContext ctx) {

        if (ctx == null) {
            return EMPTY_PARAMS;
        }

        boolean ofTopLevel = symbolStack.getCurrentScope().level == (SymbolStack.LEVEL_MAIN + 1);
        NodeList<DeclParam> ret = new NodeList<>();

        boolean paramDefaultFound = false;
        int i = 0;
        for (ParameterContext pc : ctx.parameter()) {
            DeclParam dp = (DeclParam) visit(pc);
            i++;

            if (dp.hasDefault()) {
                paramDefaultFound = true;
            } else {
                if (paramDefaultFound) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(pc), // s095
                            "parameter "
                                    + i
                                    + " must have a default value because its predecessor has one");
                }
            }

            if (ofTopLevel
                    && (dp.typeSpec.type == Type.BOOLEAN
                            || dp.typeSpec.type == Type.SYS_REFCURSOR)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(pc), // s064
                        "type "
                                + dp.typeSpec.type.plcName
                                + " cannot be used as a paramter type of stored procedures");
            }

            ret.addNode(dp);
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

        DeclParamIn ret = new DeclParamIn(ctx, name, typeSpec, null);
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

        // only the default values visited during the previsit are added to the Abstract Syntax Tree
        Expr defaultVal = previsiting ? visitExpression(ctx.default_value_part()) : null;

        DeclParamIn ret = new DeclParamIn(ctx, name, typeSpec, defaultVal);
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
        DeclParamOut ret = new DeclParamOut(ctx, name, typeSpec, alsoIn);
        symbolStack.putDecl(name, ret);

        return ret;
    }

    @Override
    public TypeSpec visitPercent_type(Percent_typeContext ctx) {

        if (ctx.table_name() == null) {
            // case <variable>%TYPE
            ExprId id = visitNonFuncIdentifier(ctx.identifier()); // s000: undeclared id
            if (!(id.decl instanceof DeclIdTypeSpeced)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s001
                        id.name
                                + " may not use %TYPE because it is neither a parameter of a "
                                + "procedure/function, variable, nor constant");
            }

            return ((DeclIdTypeSpeced) id.decl).typeSpec();
        } else {
            // case <table>.<column>%TYPE
            String table = Misc.getNormalizedText(ctx.table_name());
            if (table.indexOf(".") >= 0) {
                // table name contains its user schema name
                table = table.replaceAll(" ", "");
            }
            String column = Misc.getNormalizedText(ctx.identifier());

            TypeSpec ret = new TypeSpecPercent(ctx, table, column, typeVisitMode);
            semanticQuestions.put(ret, new ServerAPI.ColumnType(table, column));
            return ret;
        }
    }

    @Override
    public TypeSpec visitPercent_rowtype(Percent_rowtypeContext ctx) {

        List<Misc.Pair<String, Type>> selectList = null;
        boolean ofTable = true;

        String row = Misc.getNormalizedText(ctx.row_name());
        if (row.indexOf(".") < 0) {
            // 'row' can actually be a cursor name
            // If it actually is, and is also a table name, then it is considered to be a cursor.
            // That is, a cursor definition overrides a table definition.
            ExprId id;
            // decided here because the call below throws the same UndeclaredId for a hidden name
            boolean hidden = isHiddenCorrelationName(symbolStack.getDeclForIdExpr(row));
            try {
                id = visitNonFuncIdentifier(ctx.row_name().name);
                if (id.decl instanceof DeclCursor) {
                    ofTable = false; // of a cursor
                    selectList = ((DeclCursor) id.decl).staticSql.selectList;
                } else {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s076
                            "%ROWTYPE cannot be applied to a non-cursor variable " + row);
                }
            } catch (UndeclaredId e) {
                // OK: 'row' is not a local variable
                if (hidden) {
                    noteHiddenCorrelationName(row, ctx, row + "%ROWTYPE");
                }
            }
        } else {
            row = row.replaceAll(" ", ""); // it can have spaces
        }

        if (selectList == null) {
            // row can be a table name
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

            StaticSql staticSql = checkAndConvertStaticSql(false, sws, ctx);
            selectList = staticSql.selectList;
            assert selectList != null;
        }

        if (selectList.size() == 0) {
            throw new RuntimeException(row + " has no columns"); // unlikely ...
        }

        return new TypeSpec(ctx, TypeRecord.getInstance(iStore, ofTable, row, selectList));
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

            String text = ctx.FLOATING_POINT_NUM().getText().toLowerCase();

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

    @Override
    public Expr visitRecord_field(Record_fieldContext ctx) {

        String fieldName = Misc.getNormalizedText(ctx.field);

        if (ctx.COLON() != null) {
            return visitCorrelationField(Misc.getNormalizedText(ctx.record), fieldName, ctx);
        }

        try {
            ExprId record = visitRecordOfField(ctx.record);
            if (!isRecordId(record)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.record), // s008
                        "field lookup is only allowed for records");
            }

            noteCorrelationField(record, fieldName);
            return new ExprField(ctx, record, fieldName);

        } catch (UndeclaredId e) {

            String msg = e.getMessage();

            if (fieldName.equals("CURRENT_VALUE")
                    || fieldName.equals("NEXT_VALUE")
                    || fieldName.equals("CURRVAL")
                    || fieldName.equals("NEXTVAL")) {

                setConnectionRequired(ctx);

                String recordText = Misc.getNormalizedText(ctx.record);
                // do not push a symbol table: no nested structure
                ExprSerialVal ret =
                        new ExprSerialVal(
                                ctx,
                                recordText,
                                (fieldName.equals("CURRENT_VALUE") || fieldName.equals("CURRVAL"))
                                        ? ExprSerialVal.SerialVal.CURR_VAL
                                        : ExprSerialVal.SerialVal.NEXT_VAL,
                                getSqlSerialNo());
                addToSqlUses(ret);
                semanticQuestions.put(ret, new ServerAPI.SerialOrNot(recordText));
                return ret;
            } else {
                throw e; // s007: undeclared id ...
            }
        }
    }

    @Override
    public Expr visitFunction_call(Function_callContext ctx) {

        String name = Misc.getNormalizedText(ctx.func_call_name().name);
        NodeList<Expr> args = visitFunction_argument(ctx.function_argument());

        if (ctx.func_call_name().owner != null) {
            // This has an owner name

            String owner = Misc.getNormalizedText(ctx.func_call_name().owner);
            if (owner.equals(spOwner) && name.equals(spName) && isSpFunc) {

                // OK: recursive call of the stored function being defined
                // Note that owner name is unused afterwards.
            } else {

                // This has an owner name and the target function is not the SP being defined
                // Take this as a global function call.
                setConnectionRequired(ctx);

                String uniqName = owner + '.' + name;
                ExprGlobalFuncCall ret =
                        new ExprGlobalFuncCall(ctx, uniqName, args, getSqlSerialNo());
                addToSqlUses(ret);
                semanticQuestions.put(ret, new ServerAPI.FunctionSignature(uniqName));

                return ret; // done
            }
        }

        // a correlation name is a record only before a field, so a call of it is a global one
        boolean hidden = isHiddenCorrelationName(symbolStack.getDecl(name));
        DeclFunc decl = hidden ? null : symbolStack.getDeclFunc(name);
        if (decl == null) {

            if (hidden) {
                noteHiddenCorrelationName(name, ctx, name + "()");
            }

            setConnectionRequired(ctx);

            ExprGlobalFuncCall ret = new ExprGlobalFuncCall(ctx, name, args, getSqlSerialNo());
            addToSqlUses(ret);
            semanticQuestions.put(ret, new ServerAPI.FunctionSignature(name));

            return ret;
        } else {
            if (decl.scope().level == SymbolStack.LEVEL_PREDEFINED) {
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
                    throw new SemanticError(
                            Misc.getLineColumnOf(args.nodes.get(res - 1).ctx), // s010
                            "argument "
                                    + res
                                    + " to the function "
                                    + name
                                    + " must be updatable because it is to an OUT parameter");
                }

                ExprLocalFuncCall ret =
                        new ExprLocalFuncCall(ctx, name, args, symbolStack.getCurrentScope(), decl);
                if (decl.isNotContainedInLoop()) {
                    addToLocalRoutineCalls(ret);
                }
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

    @Override
    public AstNode visitCursor_attr_exp(Cursor_attr_expContext ctx) {

        ExprId cursor =
                visitNonFuncIdentifier(ctx.cursor_exp().identifier()); // s011: undeclared id ...
        if (!isCursorOrRefcursor(cursor)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s012
                    "cursor attributes may not be read from "
                            + cursor.name
                            + " which is neither a cursor nor a cursor reference");
        }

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

    /* TODO: restore later
    @Override
    public Expr visitList_exp(List_expContext ctx) {
        NodeList<Expr> elems = visitExpressions(ctx.expressions());
        return new ExprList(ctx, elems);
    }
     */

    @Override
    public NodeList<Decl> visitSeq_of_declare_specs(Seq_of_declare_specsContext ctx) {

        if (ctx == null) {
            return null;
        }

        Map<String, UseAndDeclLevel> saved = idUsedInCurrentDeclPart;

        // previsit declarations to support recursive or mutually recursive calls of local
        // procedures/functions
        idUsedInCurrentDeclPart = null; // We must not count the used id during the previsit
        Map<String, DeclRoutine> store = previsitDeclarations(ctx.declare_spec());
        idUsedInCurrentDeclPart = new HashMap<>();
        // put the declarations of the routines in the current symbol table
        for (String routineName : store.keySet()) {
            symbolStack.putDecl(routineName, store.get(routineName));
        }

        NodeList<Decl> ret = new NodeList<>();

        for (Declare_specContext ds : ctx.declare_spec()) {
            Decl d = (Decl) visit(ds);
            if (d != null) {
                ret.addNode(d);
            }
        }

        symbolStack.getCurrentScope().setDeclDone();

        if (saved == null) {
            idUsedInCurrentDeclPart = null;
        } else {
            int currLevel = symbolStack.getCurrentScope().level;
            for (String name : idUsedInCurrentDeclPart.keySet()) {
                UseAndDeclLevel udl = idUsedInCurrentDeclPart.get(name);
                if (udl.declLevel < currLevel) {
                    saved.put(name, udl);
                }
            }

            idUsedInCurrentDeclPart = saved;
        }

        if (ret.nodes.size() == 0) {
            return null;
        } else {
            return ret;
        }
    }

    @Override
    public AstNode visitConstant_declaration(Constant_declarationContext ctx) {

        String name = Misc.getNormalizedText(ctx.identifier());

        TypeSpec ty = (TypeSpec) visit(ctx.type_spec());
        Expr val = visitDefault_value_part(ctx.default_value_part());

        DeclConst ret = new DeclConst(ctx, name, ty, ctx.NOT() != null, val);
        symbolStack.putDecl(name, ret);

        checkRedefinitionOfUsedName(name, ctx);

        return ret;
    }

    @Override
    public AstNode visitException_declaration(Exception_declarationContext ctx) {

        String name = Misc.getNormalizedText(ctx.identifier());

        DeclException ret = new DeclException(ctx, name);
        symbolStack.putDecl(name, ret);

        checkRedefinitionOfUsedName(name, ctx);

        return ret;
    }

    @Override
    public AstNode visitVariable_declaration(Variable_declarationContext ctx) {

        String name = Misc.getNormalizedText(ctx.identifier());

        TypeSpec ty = (TypeSpec) visit(ctx.type_spec());
        Expr val = visitDefault_value_part(ctx.default_value_part());

        if (val != null
                && ty.type instanceof TypeNumeric
                && ((TypeNumeric) ty.type).precision == NumericValue.DB_DEFAULT_NUMERIC_PRECISION) {
            ExprFloat exprFloat = val instanceof ExprFloat ? (ExprFloat) val : null;
            ExprUint exprUint = val instanceof ExprUint ? (ExprUint) val : null;

            if ((exprFloat != null && exprFloat.ty == Type.NUMERIC_ANY)
                    || (exprUint != null && exprUint.ty == Type.NUMERIC_ANY)) {

                String valStr = exprFloat != null ? exprFloat.val : exprUint.val;
                NumericValue.PrecisionScale ps = NumericValue.calculatePrecisionScale(valStr);
                if (ps != null) {
                    TypeNumeric newType =
                            TypeNumeric.getInstance(iStore, ps.precision, (short) ps.scale);
                    ty.type = newType;
                }
            }
        }

        boolean isCorrelationRecord =
                isTriggerBlock()
                        && symbolStack.getCurrentScope().level == SymbolStack.LEVEL_MAIN + 1
                        && name.startsWith(CORRELATION_RECORD_PREFIX);
        String correlationName = null;
        if (isCorrelationRecord) {
            // The engine declares the record of :OBJ as __TRSP_OBJ among the declarations of
            // the procedure. The compiler keeps it under the name $OBJ instead. A block cannot
            // write a $ in a name, so no name of the block resolves to the record.
            correlationName = name.substring(CORRELATION_RECORD_PREFIX.length());
            name = CORRELATION_SYMBOL_PREFIX + correlationName;
        }

        DeclVar ret = new DeclVar(ctx, name, ty, ctx.NOT() != null, val);
        if (isCorrelationRecord) {
            ret.isCorrelationName = correlationNames.contains(correlationName);
        }
        symbolStack.putDecl(name, ret);

        checkRedefinitionOfUsedName(name, ctx);

        return ret;
    }

    @Override
    public AstNode visitCursor_definition(Cursor_definitionContext ctx) {

        setConnectionRequired(ctx);

        String name = Misc.getNormalizedText(ctx.identifier());

        symbolStack.pushSymbolTable("cursor_def", null);

        NodeList<DeclParamIn> paramList = visitCursor_parameter_list(ctx.cursor_parameter_list());

        SqlSemantics sws = getSqlSemanticsFromServer(ctx.static_sql());
        assert sws != null;
        assert sws.kind == ServerConstants.CUBRID_STMT_SELECT; // by syntax
        if (sws.intoTargetStrs != null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx.static_sql()), // s015
                    "SQL in a cursor definition may not have an INTO clause");
        }
        StaticSql staticSql = checkAndConvertStaticSql(true, sws, ctx.static_sql());

        symbolStack.popSymbolTable();

        DeclCursor ret = new DeclCursor(ctx, name, paramList, staticSql);
        symbolStack.putDecl(name, ret);

        checkRedefinitionOfUsedName(name, ctx);

        return ret;
    }

    @Override
    public DeclRoutine visitRoutine_definition(Routine_definitionContext ctx) {

        routineDefNestLevel++;
        try {
            if (ctx.LANGUAGE() != null
                    && symbolStack.getCurrentScope().level > SymbolStack.LEVEL_MAIN) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx),
                        "illegal keywords LANGUAGE PLCSQL for a local procedure/function");
            }
            String name = Misc.getNormalizedText(ctx.routine_uniq_name().name);
            boolean isFunction = (ctx.PROCEDURE() == null);

            DeclRoutine ret =
                    isFunction ? symbolStack.getDeclFunc(name) : symbolStack.getDeclProc(name);
            assert ret != null; // by the previsit

            StmtLoop.LoopOptimizables routineLoopOptimizables = ret.loopOptimizables;
            if (routineLoopOptimizables != null) {
                loopOptimizables = routineLoopOptimizables;
            }

            symbolStack.pushSymbolTable(
                    name, isFunction ? Misc.RoutineType.FUNC : Misc.RoutineType.PROC);

            visitParameter_list(ctx.parameter_list()); // just to put symbols to the symbol table

            NodeList<Decl> decls = visitSeq_of_declare_specs(ctx.seq_of_declare_specs());
            Body body = visitBody(ctx.body());
            if (body.label != null && !body.label.equals(name)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.body().label_name()),
                        String.format(
                                "label does not match the %s name %s",
                                isFunction ? "function" : "procedure", name)); // s053
            }

            symbolStack.popSymbolTable();

            if (routineLoopOptimizables != null) {
                // It is not null because loopOptimizables was null: see the previsitRoutine().
                // Restore the null.
                loopOptimizables = null;
            }

            if (isFunction && !controlFlowBlocked) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s016
                        "function " + ret.name + " can reach its end without returning a value");
            }

            ret.decls = decls;
            ret.body = body;

            if (symbolStack.getCurrentScope().level > SymbolStack.LEVEL_MAIN) {
                // check it only for local routines
                checkRedefinitionOfUsedName(name, ctx);
            }

            return ret;
        } finally {
            routineDefNestLevel--;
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

    @Override
    public StmtAssign visitAssignment_statement(Assignment_statementContext ctx) {

        Expr target = visitExpression(ctx.assign_target());
        Expr val = visitExpression(ctx.expression());

        return new StmtAssign(ctx, target, val);
    }

    @Override
    public Expr visitAssign_target(Assign_targetContext ctx) {

        if (ctx.identifier() != null) {
            ExprId id = visitNonFuncIdentifier(ctx.identifier()); // s018: undeclared id ...
            if (!id.isAssignableTo()) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.identifier()), // s019
                        Misc.getNormalizedText(ctx.identifier()) + " is not updatable");
            }

            return id;
        } else {
            assert ctx.record_field() != null;

            Expr e = visitRecord_field(ctx.record_field()); // s079: undeclared id ...
            if (e instanceof ExprField) {
                ExprField field = (ExprField) e;
                if (!field.isAssignableTo()) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.record_field()), // s080
                            nameInMessage(field.name()) + " is not updatable");
                }

                return field;
            } else if (e instanceof ExprSerialVal) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.record_field()), // s081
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
        boolean hidden = isHiddenCorrelationName(decl);
        if (hidden) {
            decl = null; // a correlation name is a record only before a field
        }
        if (decl == null) {

            if (idUsedInCurrentDeclPart != null) {
                idUsedInCurrentDeclPart.put(
                        name, new UseAndDeclLevel(ctx, SymbolStack.LEVEL_PREDEFINED));
            }

            // this is possibly a global function call

            setConnectionRequired(ctx);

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

                    if (fs.retType.type == com.cubrid.jsp.data.DBType.DB_RESULTSET) {
                        throw new SemanticError( // s439
                                Misc.getLineColumnOf(ctx),
                                "a function that returns a query result set cannot be called from PL/CSQL."
                                        + " Use JDBC CallableStatement to call it");
                    }

                    Type retType = DBTypeAdapter.getValueType(iStore, fs.retType.type);

                    ExprGlobalFuncCall egfc =
                            new ExprGlobalFuncCall(ctx, name, EMPTY_ARGS, getSqlSerialNo());
                    addToSqlUses(egfc);
                    egfc.decl =
                            new DeclFunc(
                                    null,
                                    name,
                                    null,
                                    EMPTY_PARAMS,
                                    TypeSpec.getBogus(iStore, retType));
                    ret = egfc;
                }
            }

            if (ret != null && hidden) {
                noteHiddenCorrelationName(name, ctx, name + "()");
            }

            if (ret == null) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s094
                        hidden
                                ? correlationNameUseMessage(name)
                                : "undeclared identifier '" + name + "'");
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
                if (decl.scope().level == SymbolStack.LEVEL_PREDEFINED) {
                    setConnectionRequired(ctx);
                    ExprBuiltinFuncCall ret =
                            new ExprBuiltinFuncCall(ctx, name, EMPTY_ARGS, getSqlSerialNo());
                    addToSqlUses(ret);
                    return ret;
                } else {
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
            if (decl.scope().level == SymbolStack.LEVEL_PREDEFINED) {
                setConnectionRequired(ctx);
                ExprBuiltinFuncCall ret =
                        new ExprBuiltinFuncCall(ctx, name, EMPTY_ARGS, getSqlSerialNo());
                addToSqlUses(ret);
                return ret;
            } else {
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

        DeclLabel declLabel = visitLabel_declaration(ctx.label_declaration());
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
    public DeclLabel visitLabel_declaration(Label_declarationContext ctx) {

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

        DeclLabel declLabel = visitLabel_declaration(ctx.label_declaration());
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

        DeclLabel declLabel = visitLabel_declaration(ctx.label_declaration());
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

        IdentifierContext idCtx = ctx.for_cursor().cursor_exp().identifier();
        ExprId cursor = visitNonFuncIdentifier(idCtx); // s024: undeclared id ...
        if (!(cursor.decl instanceof DeclCursor)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(idCtx), // s025
                    Misc.getNormalizedText(idCtx) + " is not a cursor");
        }
        DeclCursor declCursor = (DeclCursor) cursor.decl;

        NodeList<Expr> args = visitExpressions(ctx.for_cursor().expressions());

        if (declCursor.paramList.nodes.size() != args.nodes.size()) {
            throw new SemanticError(
                    Misc.getLineColumnOf(idCtx), // s026
                    "the number of arguments to cursor "
                            + Misc.getNormalizedText(idCtx)
                            + " does not match the number of its declared formal parameters");
        }

        String record = Misc.getNormalizedText(ctx.for_cursor().record_name());

        String label;
        DeclLabel declLabel = visitLabel_declaration(ctx.label_declaration());
        if (declLabel == null) {
            label = null;
        } else {
            label = declLabel.name;
            symbolStack.putDeclLabel(label, declLabel);
        }

        TypeRecord recTy =
                TypeRecord.getInstance(
                        iStore, false, declCursor.name, declCursor.staticSql.selectList);
        DeclVar recDecl =
                new DeclVar(
                        ctx.for_cursor().record_name(),
                        record,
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
        DeclLabel declLabel = visitLabel_declaration(ctx.label_declaration());
        if (declLabel == null) {
            label = null;
        } else {
            label = declLabel.name;
            symbolStack.putDeclLabel(label, declLabel);
        }

        TypeRecord recTy = TypeRecord.getInstance(iStore, false, record, staticSql.selectList);
        DeclVar declForRecord =
                new DeclVar(recNameCtx, record, new TypeSpec(null, recTy), false, null);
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

        String name = Misc.getNormalizedText(ctx.identifier());

        DeclException decl = symbolStack.getDeclException(name);
        if (decl == null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s029
                    "undeclared exception " + name);
        }

        Scope scope = symbolStack.getCurrentScope();

        return new ExName(ctx, name, scope, decl);
    }

    @Override
    public StmtReturn visitReturn_statement(Return_statementContext ctx) {

        controlFlowBlocked = true; // s017-5

        Misc.RoutineType routineType = symbolStack.getCurrentScope().routineType;
        if (ctx.expression() == null) {
            if (routineType != Misc.RoutineType.PROC) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s030
                        "function "
                                + symbolStack.getCurrentScope().routine
                                + " must return a value");
            }
            return new StmtReturn(ctx, null, null);
        } else {
            if (routineType != Misc.RoutineType.FUNC) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s031
                        "procedure "
                                + symbolStack.getCurrentScope().routine
                                + " may not return a value");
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

        IdentifierContext idCtx = ctx.cursor_exp().identifier();

        ExprId cursor = visitNonFuncIdentifier(idCtx); // s032: undeclared id ...
        if (!isCursorOrRefcursor(cursor)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(idCtx), // s033
                    cursor.name
                            + " may not be closed because it is neither a cursor nor a cursor reference");
        }

        return new StmtCursorClose(ctx, cursor);
    }

    @Override
    public AstNode visitOpen_statement(Open_statementContext ctx) {

        setConnectionRequired(ctx);

        IdentifierContext idCtx = ctx.cursor_exp().identifier();

        ExprId cursor = visitNonFuncIdentifier(idCtx); // s034: undeclared id ...
        if (!(cursor.decl instanceof DeclCursor)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(idCtx), // s035
                    cursor.name + " may not be opened because it is not a cursor");
        }
        DeclCursor decl = (DeclCursor) cursor.decl;

        NodeList<Expr> args = visitExpressions(ctx.expressions());

        if (decl.paramList.nodes.size() != args.nodes.size()) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx.expressions()), // s036
                    "the number of arguments to cursor "
                            + Misc.getNormalizedText(idCtx)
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

        IdentifierContext idCtx = ctx.cursor_exp().identifier();
        ExprId cursor = visitNonFuncIdentifier(idCtx); // s037: undeclared id ...
        if (!isCursorOrRefcursor(cursor)) {
            throw new SemanticError(
                    Misc.getLineColumnOf(idCtx), // s038
                    cursor.name
                            + " may not be fetched becaused it is neither a cursor nor a cursor reference");
        }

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
        if (((DeclIdTypeSpeced) refCursor.decl).typeSpec().type != Type.SYS_REFCURSOR) {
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
        setDataAccessLevel(ServerConstants.SP_SQL_TYPE_CONTAINS_SQL);
        return new StmtCommit(ctx);
    }

    @Override
    public StmtRollback visitRollback_statement(Rollback_statementContext ctx) {
        setConnectionRequired(ctx);
        setDataAccessLevel(ServerConstants.SP_SQL_TYPE_CONTAINS_SQL);
        return new StmtRollback(ctx);
    }

    private static final Set<String> dbmsOutputProc =
            new TreeSet<>(
                    Arrays.asList("DISABLE", "ENABLE", "GET_LINE", "NEW_LINE", "PUT_LINE", "PUT"));

    @Override
    public Stmt visitProcedure_call(Procedure_callContext ctx) {

        String name = Misc.getNormalizedText(ctx.proc_call_name().name);
        NodeList<Expr> args = visitFunction_argument(ctx.function_argument());

        if (ctx.proc_call_name().owner != null) {
            // This has an owner name

            String owner = Misc.getNormalizedText(ctx.proc_call_name().owner);
            if (owner.equals(spOwner)
                    && ctx.proc_call_name().DBMS_OUTPUT() == null
                    && name.equals(spName)
                    && !isSpFunc) {

                // OK: recursive call of the stored procedure being defined
                // Note that owner name is unused afterwards.
            } else {

                // This has an owner name and the target procedure is not the SP being defined
                // Take this as a global procedure call.
                setConnectionRequired(ctx);

                String uniqName = owner + '.' + name;
                StmtGlobalProcCall ret =
                        new StmtGlobalProcCall(ctx, uniqName, args, getSqlSerialNo());
                addToSqlUses(ret);
                semanticQuestions.put(ret, new ServerAPI.ProcedureSignature(uniqName));

                return ret; // done
            }
        }

        if (ctx.proc_call_name().DBMS_OUTPUT() != null && dbmsOutputProc.contains(name)) {

            if (parallelEnabled) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx),
                        "Stored functions declared with PARALLEL_ENABLE cannot use DBMS_OUTPUT package");
            }

            // DBMS_OUTPUT is not an actual package but just a syntactic "ornament" to ease
            // migration from Oracle.
            // NOTE: users cannot define a procedure of this name because of '$'
            name = "DBMS_OUTPUT$" + name;
        }

        // a correlation name is a record only before a field, so a call of it is a global one
        boolean hidden = isHiddenCorrelationName(symbolStack.getDecl(name));
        DeclProc decl = hidden ? null : symbolStack.getDeclProc(name);
        if (decl == null) {

            if (hidden) {
                noteHiddenCorrelationName(name, ctx, name + "()");
            }

            setConnectionRequired(ctx);

            StmtGlobalProcCall ret = new StmtGlobalProcCall(ctx, name, args, getSqlSerialNo());
            addToSqlUses(ret);
            semanticQuestions.put(ret, new ServerAPI.ProcedureSignature(name));

            return ret;
        } else {
            int res = checkArguments(args, decl.paramList);
            if (res < 0) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s044
                        "the number of arguments to procedure "
                                + Misc.detachPkgName(name)
                                + " does not match the number of its formal parameters");
            } else if (res > 0) {
                throw new SemanticError(
                        Misc.getLineColumnOf(args.nodes.get(res - 1).ctx), // s045
                        "argument "
                                + res
                                + " to the procedure "
                                + Misc.detachPkgName(name)
                                + " must be updatable because it is to an OUT parameter");
            }

            StmtLocalProcCall ret =
                    new StmtLocalProcCall(ctx, name, args, symbolStack.getCurrentScope(), decl);
            if (decl.isNotContainedInLoop()) {
                addToLocalRoutineCalls(ret);
            }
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
        if (loopOptimizables != null) {
            if (dynSql instanceof ExprStr
                    && !patternExecutePrepared.matcher(((ExprStr) dynSql).val).find()) {
                // only when it is a fixed string, and not EXECUTE of a statement prepared by name
                loopOptimizables.sqlUses.add(ret);
            }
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
            if ("OTHERS".equals(c.getText().toUpperCase())) {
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

    private static boolean isCursorOrRefcursor(ExprId id) {

        DeclId decl = id.decl;
        return (decl instanceof DeclCursor
                || ((decl instanceof DeclVar || decl instanceof DeclParam)
                        && ((DeclIdTypeSpeced) decl).typeSpec().type == Type.SYS_REFCURSOR));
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

    private final String spOwner;
    private final String compileSeqNo;

    // lines before the code of the user, subtracted from a line written in a message
    private final int lineOffset;

    // correlation names of a trigger given by the request, in upper case
    private final Set<String> correlationNames = new HashSet<>();
    // true while resolving the record of a field, the only place a correlation name is a record
    private boolean resolvingRecordOfField = false;
    // correlation names resolved as a table or a function, with their first use
    // and the form of the use qualified by an owner, such as OBJ%ROWTYPE or OBJ()
    private final LinkedHashMap<String, Misc.Pair<ParserRuleContext, String>>
            hiddenCorrelationNameUses = new LinkedHashMap<>();
    // fields of the correlation names that are read, keyed by "NAME.FIELD"
    private final LinkedHashMap<String, CompileInfo.CorrelationUse> correlationUses =
            new LinkedHashMap<>();

    private static boolean isCorrelationName(Decl decl) {
        return decl instanceof DeclVar && ((DeclVar) decl).isCorrelationName;
    }

    // A correlation name is resolved as a record only before a field, such as OBJ of OBJ.QTY.
    // Elsewhere it is resolved as if it were not declared, so it may be a table or a function.
    // The procedure the engine stores declares only the names whose fields are read,
    // so the check resolves the other uses as that procedure will.
    // A name whose fields are also read is a record in that procedure.
    // checkCorrelationNameUses refuses such a name.
    private boolean isHiddenCorrelationName(Decl decl) {
        return !resolvingRecordOfField && isCorrelationName(decl);
    }

    private static String correlationNameUseMessage(String name) {
        return "correlation name "
                + name
                + " can be used only with a column, such as "
                + name
                + ".column";
    }

    private ExprId visitRecordOfField(IdentifierContext ctx) {
        return visitRecordOfField(Misc.getNormalizedText(ctx), ctx);
    }

    private ExprId visitRecordOfField(String name, ParserRuleContext ctx) {
        boolean saved = resolvingRecordOfField;
        resolvingRecordOfField = true;
        try {
            return visitNonFuncIdentifier(name, ctx);
        } finally {
            resolvingRecordOfField = saved;
        }
    }

    private void noteHiddenCorrelationName(String name, ParserRuleContext ctx, String form) {
        hiddenCorrelationNameUses.putIfAbsent(name, new Misc.Pair<>(ctx, form));
    }

    // Refuses a correlation name that is read with a field and also used as a table or a function.
    // The procedure the engine stores declares that name as a record.
    // So the other use would change its meaning there.
    public void checkCorrelationNameUses() {
        Set<String> readNames = new HashSet<>();
        for (CompileInfo.CorrelationUse u : correlationUses.values()) {
            readNames.add(u.name);
        }

        for (Map.Entry<String, Misc.Pair<ParserRuleContext, String>> e :
                hiddenCorrelationNameUses.entrySet()) {
            String name = e.getKey();
            if (readNames.contains(name)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(e.getValue().e1),
                        "correlation name "
                                + name
                                + " is read as "
                                + name
                                + ".column, so "
                                + name
                                + " cannot also be used for a table or a function."
                                + " Qualify it with its owner, such as dba."
                                + e.getValue().e2);
            }
        }
    }

    // prefix of the record the engine declares for a correlation name, such as __TRSP_OBJ for :OBJ
    private static final String CORRELATION_RECORD_PREFIX = "__TRSP_";
    // prefix of the name the compiler keeps the record under, such as $OBJ.
    // A block cannot write a $ in a name, and Java takes it
    private static final String CORRELATION_SYMBOL_PREFIX = "$";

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
                    ":" + name + " is not a correlation name. Only a trigger block has them");
        }

        ExprId record;
        try {
            record = visitRecordOfField(CORRELATION_SYMBOL_PREFIX + name, ctx);
        } catch (UndeclaredId e) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx),
                    ":" + name + " is not a correlation name of this trigger");
        }
        String f = Misc.getNormalizedText(field);
        noteCorrelationField(record, f);
        return new ExprField(ctx, record, f);
    }

    // the name a message shows for a target, such as :NEW.QTY for a field of a correlation name
    private static String nameInMessage(String name) {
        if (name.startsWith(CORRELATION_SYMBOL_PREFIX)) {
            return ":" + name.substring(CORRELATION_SYMBOL_PREFIX.length());
        }
        return name;
    }

    private void noteCorrelationField(ExprId record, String field) {
        if (isCorrelationName(record.decl)) {
            String f = Misc.getNormalizedText(field);
            String n = record.decl.name().substring(CORRELATION_SYMBOL_PREFIX.length());
            correlationUses.putIfAbsent(n + "." + f, new CompileInfo.CorrelationUse(n, f));
        }
    }

    private StmtLoop.LoopOptimizables loopOptimizables = null;

    private String spName;
    private boolean isSpFunc;

    private int exHandlerDepth;

    private boolean connectionRequired = false;
    private boolean parallelEnabled = false;

    private boolean controlFlowBlocked;

    private boolean previsiting;
    private int routineDefNestLevel;
    private int sqlSerialNo;

    private int getSqlSerialNo() {
        return sqlSerialNo++;
    }

    private void setConnectionRequired(ParserRuleContext ctx) {
        if (parallelEnabled) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx),
                    "Stored functions declared with PARALLEL_ENABLE cannot use a feature that calls DB server");
        }

        connectionRequired = true;
    }

    private void checkRedefinitionOfUsedName(String name, ParserRuleContext declCtx) {

        assert idUsedInCurrentDeclPart != null;
        UseAndDeclLevel forwardRef = idUsedInCurrentDeclPart.get(name);
        if (forwardRef != null) {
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
        boolean hidden = isHiddenCorrelationName(decl);
        if (hidden) {
            decl = null; // a correlation name is a record only before a field
        }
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
            throw new UndeclaredId(
                    Misc.getLineColumnOf(ctx),
                    hidden ? correlationNameUseMessage(name) : "undeclared id " + name);
        } else {
            return ret;
        }
    }

    private void previsitConstant_declaration(Constant_declarationContext ctx) {

        previsiting = true;

        String name = Misc.getNormalizedText(ctx.identifier());
        TypeSpec ty = (TypeSpec) visit(ctx.type_spec());
        DeclConst ret = new DeclConst(ctx, name, ty, ctx.NOT() != null, null);
        symbolStack.putDecl(name, ret);

        previsiting = false;
    }

    private void previsitVariable_declaration(Variable_declarationContext ctx) {

        previsiting = true;

        String name = Misc.getNormalizedText(ctx.identifier());
        TypeSpec ty = (TypeSpec) visit(ctx.type_spec());
        DeclVar ret = new DeclVar(ctx, name, ty, ctx.NOT() != null, null);
        symbolStack.putDecl(name, ret);

        previsiting = false;
    }

    private void previsitCursor_definition(Cursor_definitionContext ctx) {

        previsiting = true;

        String name = Misc.getNormalizedText(ctx.identifier());
        symbolStack.pushSymbolTable("cursor_def", null);
        NodeList<DeclParamIn> paramList = visitCursor_parameter_list(ctx.cursor_parameter_list());
        SqlSemantics sws = getSqlSemanticsFromServer(ctx.static_sql());
        assert sws != null;
        assert sws.kind == ServerConstants.CUBRID_STMT_SELECT; // by syntax
        if (sws.intoTargetStrs != null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx.static_sql()), // s015
                    "SQL in a cursor definition may not have an INTO clause");
        }
        StaticSql staticSql = checkAndConvertStaticSql(false, sws, ctx.static_sql());
        symbolStack.popSymbolTable();
        DeclCursor ret = new DeclCursor(ctx, name, paramList, staticSql);
        symbolStack.putDecl(name, ret);

        previsiting = false;
    }

    private void previsitRoutine_definition(
            Routine_definitionContext ctx, Map<String, DeclRoutine> store) {

        int scopeLevel = symbolStack.getCurrentScope().level;

        StmtLoop.LoopOptimizables routineLoopOptimizables = null;
        if (scopeLevel > SymbolStack.LEVEL_MAIN && loopOptimizables == null) {
            // This declaration part is not included in a loop.
            // Prepare my own loop optimizables bag.
            loopOptimizables = routineLoopOptimizables = new StmtLoop.LoopOptimizables();
        }

        previsiting = true;
        try {

            String name = Misc.getNormalizedText(ctx.routine_uniq_name().name);

            if (scopeLevel > SymbolStack.LEVEL_MAIN) {

                // local procedure/function

                if (ctx.LANGUAGE() != null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.LANGUAGE()), // s083
                            "illegal keywords LANGUAGE PLCSQL for a local procedure/function");
                }
                if (!ctx.authid_spec().isEmpty()) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.authid_spec().get(0)), // s084
                            "illegal keyword AUTHID for a local procedure/function");
                }
                if (!ctx.parallel_enable_spec().isEmpty()) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.parallel_enable_spec().get(0)), // s440
                            "illegal keyword PARALLEL_ENABLE for a local procedure/function");
                }
                if (ctx.routine_uniq_name().owner != null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx.routine_uniq_name().owner), // s085
                            "owner specification is not allowed for local procedures/functions");
                }
            } else {

                // SP being defined

                assert scopeLevel == SymbolStack.LEVEL_MAIN;
                if (ctx.routine_uniq_name().owner != null) {
                    String owner = Misc.getNormalizedText(ctx.routine_uniq_name().owner);
                    assert owner.equals(spOwner);
                }
                spName = name;
                isSpFunc = (ctx.PROCEDURE() == null);

                if (!ctx.parallel_enable_spec().isEmpty()) {
                    parallelEnabled = true;
                }
            }

            // The option list accepts the specifications in any order and any number, so reject
            // repetitions here. Placed after the branch above on purpose: a local routine rejects
            // AUTHID and PARALLEL_ENABLE outright there, and what is left for it to check is a
            // repeated DETERMINISTIC.
            if (ctx.authid_spec().size() > 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.authid_spec().get(1)), // s441
                        "AUTHID is specified more than once");
            }
            if (ctx.deterministic_spec().size() > 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.deterministic_spec().get(1)), // s442
                        "DETERMINISTIC is specified more than once");
            }
            if (ctx.parallel_enable_spec().size() > 1) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx.parallel_enable_spec().get(1)), // s443
                        "PARALLEL_ENABLE is specified more than once");
            }

            // push a temporary symbol table, in order not to corrupt the current symbol table with
            // the
            // parameters
            symbolStack.pushSymbolTable("temp", null);
            NodeList<DeclParam> paramList = visitParameter_list(ctx.parameter_list());
            symbolStack.popSymbolTable();

            if (ctx.PROCEDURE() == null) {
                // function
                if (ctx.RETURN() == null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s050
                            "function " + name + " must specify its return type");
                }

                TypeSpec retTypeSpec;
                try {
                    typeVisitMode = TYPE_VISIT_RETURN;
                    retTypeSpec = (TypeSpec) visit(ctx.type_spec());
                } finally {
                    typeVisitMode = TYPE_VISIT_NORMAL;
                }

                Type retType = retTypeSpec.type;
                if (scopeLevel == SymbolStack.LEVEL_MAIN) { // at top level
                    if (retType == Type.BOOLEAN) {
                        throw new SemanticError(
                                Misc.getLineColumnOf(ctx.type_spec()), // s065
                                "type "
                                        + retType.plcName
                                        + " cannot be used as a return type of stored functions");
                    }
                }
                DeclFunc ret =
                        new DeclFunc(ctx, name, routineLoopOptimizables, paramList, retTypeSpec);
                symbolStack.putDecl(name, ret);
                if (store != null) {
                    store.put(name, ret);
                }
            } else {
                // procedure
                if (ctx.RETURN() != null) {
                    throw new SemanticError(
                            Misc.getLineColumnOf(ctx), // s051
                            "procedure " + name + " may not specify a return type");
                }
                DeclProc ret = new DeclProc(ctx, name, routineLoopOptimizables, paramList);
                symbolStack.putDecl(name, ret);
                if (store != null) {
                    store.put(name, ret);
                }
            }
        } finally {
            previsiting = false;
            if (routineLoopOptimizables != null) {
                // it is not null because loopOptimizables was null; restore the null
                loopOptimizables = null;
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
            if (cs.length == 2 && isTriggerBlock()) {
                return visitCorrelationField(cs[0], cs[1], ctx);
            }
            // :R.F of a record of a procedure is taken for R.F, as before
        }
        String[] split = hostExpr.split("\\.");
        if (split.length == 1) {

            return visitNonFuncIdentifier(hostExpr, ctx); // s408: undeclared id ...

        } else if (split.length == 2) {

            ExprId record = visitRecordOfField(split[0], ctx); // s432: undeclared id ...
            if (!isRecordId(record)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(ctx), // s433
                        split[0] + " is not a record");
            }

            noteCorrelationField(record, split[1]);
            return new ExprField(ctx, record, split[1]);

        } else {
            throw new SemanticError(
                    Misc.getLineColumnOf(ctx), // s431
                    "invalid form of a host expression " + hostExpr);
        }
    }

    private void setDataAccessLevel(int level) {

        if (level > this.dataAccessLevel) {
            this.dataAccessLevel = level;
        }
    }

    private StaticSql checkAndConvertStaticSql(
            boolean updateDataAccessLevel, SqlSemantics sws, ParserRuleContext ctx) {

        LinkedHashMap<Expr, Type> hostExprs = new LinkedHashMap<>();
        List<Misc.Pair<String, Type>> selectList = null;
        ArrayList<Expr> intoTargetList = null;

        if (updateDataAccessLevel) {
            switch (sws.kind) {
                case ServerConstants.CUBRID_STMT_INSERT:
                case ServerConstants.CUBRID_STMT_UPDATE:
                case ServerConstants.CUBRID_STMT_DELETE:
                case ServerConstants.CUBRID_STMT_TRUNCATE:
                case ServerConstants.CUBRID_STMT_MERGE:
                    setDataAccessLevel(ServerConstants.SP_SQL_TYPE_MODIFIES_SQL_DATA);
                    break;

                case ServerConstants.CUBRID_STMT_SELECT:
                    if (sws.hasTableAccess) {
                        setDataAccessLevel(ServerConstants.SP_SQL_TYPE_READS_SQL_DATA);
                    } else {
                        setDataAccessLevel(ServerConstants.SP_SQL_TYPE_CONTAINS_SQL);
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
                        if (decl instanceof DeclIdTypeSpeced) {
                            ty = ((DeclIdTypeSpeced) decl).typeSpec().type;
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
                                nameInMessage(((AssignTarget) target).name())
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
            if ((params[i].mode & ServerConstants.PARAM_MODE_OUT) != 0) {
                boolean alsoIn = (params[i].mode & ServerConstants.PARAM_MODE_IN) != 0;
                paramList.nodes.add(new DeclParamOut(null, "p" + i, tySpec, alsoIn));
            } else {
                Expr defaultVal = params[i].hasDefault ? SP_PARAM_DEFAULT_VAL_DUMMY : null;
                paramList.nodes.add(new DeclParamIn(null, "p" + i, tySpec, defaultVal));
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
        String lowercased = sqlText.toLowerCase();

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
            dependenciesOfStaticSql.addAll(ss.dependencies);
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

    private Map<String, DeclRoutine> previsitDeclarations(Iterable<Declare_specContext> declSpecs) {

        Map<String, DeclRoutine> ret = new HashMap<>();

        // Scan the declarations for the procedures and functions (routines)
        // in order for the effect of their forward declarations.
        // Variables and constants are also scanned to support their %type appearing in the
        // parameter and/or return types of the routines

        symbolStack.pushSymbolTable("temp", null);
        for (Declare_specContext ds : declSpecs) {

            ParserRuleContext d;

            d = ds.constant_declaration();
            if (d != null) {
                // case of constant_declaration
                previsitConstant_declaration((Constant_declarationContext) d);
            } else if ((d = ds.variable_declaration()) != null) {
                // case of variable_declaration
                previsitVariable_declaration((Variable_declarationContext) d);
            } else if ((d = ds.cursor_definition()) != null) {
                // case of variable_declaration
                previsitCursor_definition((Cursor_definitionContext) d);
            } else if ((d = ds.routine_definition()) != null) {
                // case of routine_definition
                previsitRoutine_definition((Routine_definitionContext) d, ret);
            }
        }
        symbolStack.popSymbolTable(); // pop the temporary symbol table

        return ret;
    }

    private void addToSqlUses(SqlUse node) {

        if (loopOptimizables != null) {

            if (routineDefNestLevel > 1 && !node.usingRef()) {
                // this sql-using construct resides in a routine definition, in which case
                // it must use reference of Statement regardless of its default setting of usingRef
                node.setToUseRef();
            }
            loopOptimizables.sqlUses.add(node);
        }
    }

    private void addToLocalRoutineCalls(LocalRoutineCall node) {

        if (loopOptimizables != null) {
            loopOptimizables.localRoutineCalls.add(node);
        }
    }
}

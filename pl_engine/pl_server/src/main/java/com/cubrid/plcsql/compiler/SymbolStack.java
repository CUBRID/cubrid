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

import com.cubrid.plcsql.compiler.annotation.Operator;
import com.cubrid.plcsql.compiler.ast.*;
import com.cubrid.plcsql.compiler.error.SemanticError;
import com.cubrid.plcsql.compiler.type.Type;
import com.cubrid.plcsql.compiler.type.TypeVariadic;
import java.lang.reflect.Method;
import java.lang.reflect.Modifier;
import java.util.Arrays;
import java.util.HashMap;
import java.util.LinkedList;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.stream.Collectors;

public class SymbolStack {

    public static final List<String> noParenBuiltInFunc =
            Arrays.asList(
                    "SYS_DATE",
                    "SYS_DATETIME",
                    "SYS_TIME",
                    "SYS_TIMESTAMP",
                    "SYSDATE",
                    "SYSDATETIME",
                    "SYSTIME",
                    "SYSTIMESTAMP");

    public static final int LEVEL_PREDEFINED = 0;
    public static final int LEVEL_MAIN = 1;

    // -------------------------------------------------------
    // Static area - common to all symbol stack instances
    //

    // NOTE: never changing after its initialization in the SymbolStack class initilization
    private static final Map<String, FuncOverloads> operators = new HashMap<>();

    private static SymbolTable predefinedSymbols =
            new SymbolTable(new Scope(null, null, "%predefined_0", LEVEL_PREDEFINED));

    private static void addOperatorDecls() {

        // add SpLib staic methods corresponding to operators

        Class c = null;
        try {
            c = Class.forName("com.cubrid.plcsql.predefined.sp.SpLib");
        } catch (ClassNotFoundException e) {
            assert false : "SpLib class not found";
        }

        Method[] methods = c.getMethods();
        for (Method m : methods) {
            if ((m.getModifiers() & Modifier.STATIC) > 0) {
                String name = m.getName();
                if (name.startsWith("op")) {
                    // System.out.println("temp: " + m.getName());

                    Operator opAnnot = m.getAnnotation(Operator.class);
                    if (opAnnot != null) {

                        // parameter types
                        Class[] paramTypes = m.getParameterTypes();
                        NodeList<DeclParam> params = new NodeList<>();

                        int i = 0;
                        for (Class pt : paramTypes) {
                            String typeName = pt.getTypeName();
                            // System.out.println("  " + typeName);
                            Type paramType = Type.ofJavaName(typeName);
                            assert paramType != null;

                            DeclParamIn p =
                                    new DeclParamIn(
                                            null,
                                            "p" + i,
                                            null, // comment
                                            TypeSpec.getBogus(null, paramType),
                                            false,
                                            null);
                            params.addNode(p);
                            i++;
                        }

                        // return type
                        String typeName = m.getReturnType().getTypeName();
                        // System.out.println("  =>" + typeName);
                        Type retType = Type.ofJavaName(typeName);
                        assert retType != null;

                        // add op
                        DeclFunc op =
                                new DeclFunc(
                                        null,
                                        name,
                                        null,
                                        null,
                                        null,
                                        true,
                                        params,
                                        0,
                                        TypeSpec.getBogus(null, retType));
                        putOperator(name, op, opAnnot.coercionScheme());
                    }
                }
            }
        }
    }

    private static void addDbmsOutputProcedures() {

        DeclProc dp;

        // disable
        dp =
                new DeclProc(
                        null,
                        "DBMS_OUTPUT$DISABLE",
                        null,
                        null,
                        null,
                        true,
                        new NodeList<DeclParam>(),
                        0);
        putDeclTo(predefinedSymbols, "DBMS_OUTPUT$DISABLE", dp);

        // enable
        dp =
                new DeclProc(
                        null,
                        "DBMS_OUTPUT$ENABLE",
                        null,
                        null,
                        null,
                        true,
                        new NodeList<DeclParam>()
                                .addNode(
                                        new DeclParamIn(
                                                null,
                                                "size",
                                                null,
                                                TypeSpec.getBogus(null, Type.INT),
                                                true,
                                                new ExprUint(null, "20000", Type.INT))),
                        0);
        putDeclTo(predefinedSymbols, "DBMS_OUTPUT$ENABLE", dp);

        // get_line
        dp =
                new DeclProc(
                        null,
                        "DBMS_OUTPUT$GET_LINE",
                        null,
                        null,
                        null,
                        true,
                        new NodeList<DeclParam>()
                                .addNode(
                                        new DeclParamOut(
                                                null,
                                                "line",
                                                null,
                                                TypeSpec.getBogus(null, Type.STRING_ANY),
                                                false))
                                .addNode(
                                        new DeclParamOut(
                                                null,
                                                "status",
                                                null,
                                                TypeSpec.getBogus(null, Type.INT),
                                                false)),
                        0);
        putDeclTo(predefinedSymbols, "DBMS_OUTPUT$GET_LINE", dp);

        // get_lines
        dp =
                new DeclProc(
                        null,
                        "DBMS_OUTPUT$GET_LINES",
                        null,
                        null,
                        null,
                        true,
                        new NodeList<DeclParam>()
                                .addNode(
                                        new DeclParamOut(
                                                null,
                                                "lines",
                                                null,
                                                TypeSpec.getBogus(null, Type.STRING_ANY),
                                                false))
                                .addNode(
                                        new DeclParamOut(
                                                null,
                                                "numlines",
                                                null,
                                                TypeSpec.getBogus(null, Type.INT),
                                                true)),
                        0);
        putDeclTo(predefinedSymbols, "DBMS_OUTPUT$GET_LINES", dp);

        // new_line
        dp =
                new DeclProc(
                        null,
                        "DBMS_OUTPUT$NEW_LINE",
                        null,
                        null,
                        null,
                        true,
                        new NodeList<DeclParam>(),
                        0);
        putDeclTo(predefinedSymbols, "DBMS_OUTPUT$NEW_LINE", dp);

        // put_line
        dp =
                new DeclProc(
                        null,
                        "DBMS_OUTPUT$PUT_LINE",
                        null,
                        null,
                        null,
                        true,
                        new NodeList<DeclParam>()
                                .addNode(
                                        new DeclParamIn(
                                                null,
                                                "s",
                                                null,
                                                TypeSpec.getBogus(null, Type.STRING_ANY),
                                                false,
                                                null)),
                        0);
        putDeclTo(predefinedSymbols, "DBMS_OUTPUT$PUT_LINE", dp);

        // put
        dp =
                new DeclProc(
                        null,
                        "DBMS_OUTPUT$PUT",
                        null,
                        null,
                        null,
                        true,
                        new NodeList<DeclParam>()
                                .addNode(
                                        new DeclParamIn(
                                                null,
                                                "s",
                                                null,
                                                TypeSpec.getBogus(null, Type.STRING_ANY),
                                                false,
                                                null)),
                        0);
        putDeclTo(predefinedSymbols, "DBMS_OUTPUT$PUT", dp);
    }

    private static void addBuiltinFunctions() {

        List<String> funcNames =
                Arrays.asList(

                        // bit
                        "BIT_AND",
                        "BIT_COUNT",
                        "BIT_OR",
                        "BIT_XOR",

                        // string
                        "ASCII",
                        "BIN",
                        "BIT_LENGTH",
                        "CHAR_LENGTH",
                        "CHARACTER_LENGTH",
                        "LENGTHB",
                        "LENGTH",
                        "CHR",
                        "CONCAT",
                        "CONCAT_WS",
                        "ELT",
                        "FIELD",
                        "FIND_IN_SET",
                        "FROM_BASE64",
                        "INSERT",
                        "INSTR",
                        "LCASE",
                        "LOWER",
                        "LEFT",
                        "LOCATE",
                        "LPAD",
                        "LTRIM",
                        "MID",
                        "OCTET_LENGTH",
                        "POSITION",
                        "REPEAT",
                        "REPLACE",
                        "REVERSE",
                        "RIGHT",
                        "RPAD",
                        "RTRIM",
                        "SPACE",
                        "STRCMP",
                        "SUBSTR",
                        "SUBSTRB", // not in the user manual
                        "SUBSTRING",
                        "SUBSTRING_INDEX",
                        "TO_BASE64",
                        "TRANSLATE",
                        "TRIM",
                        "UCASE",
                        "UPPER",

                        // regular expression
                        "REGEXP_COUNT",
                        "REGEXP_INSTR",
                        "REGEXP_LIKE",
                        "REGEXP_REPLACE",
                        "REGEXP_SUBSTR",

                        // numeric/mathematical
                        "ABS",
                        "ACOS",
                        "ASIN",
                        "ATAN",
                        "ATAN2",
                        "CEIL",
                        "CONV",
                        "COS",
                        "COT",
                        "CRC32",
                        "DEGREES",
                        "DRANDOM",
                        "DRAND",
                        "EXP",
                        "FLOOR",
                        "HEX",
                        "LN",
                        "LOG",
                        "LOG2",
                        "LOG10",
                        "MOD",
                        "PI",
                        "POW",
                        "POWER",
                        "RADIANS",
                        "RANDOM",
                        "RAND",
                        "ROUND",
                        "SIGN",
                        "SIN",
                        "SQRT",
                        "TAN",
                        "TRUNC",
                        "TRUNCATE",
                        "WIDTH_BUCKET",

                        // date/time
                        "ADD_MONTHS",
                        "ADDDATE",
                        "ADDTIME",
                        "CURDATE",
                        "CURRENT_DATE",
                        "CURRENT_DATETIME",
                        "CURRENT_TIME",
                        "CURRENT_TIMESTAMP",
                        "CURTIME",
                        "DATE",
                        "DATE_ADD",
                        "DATE_SUB",
                        "DATEDIFF",
                        "DAY",
                        "DAYOFMONTH",
                        "DAYOFWEEK",
                        "DAYOFYEAR",
                        "EXTRACT",
                        "FROM_DAYS",
                        "FROM_TZ",
                        "FROM_UNIXTIME",
                        "HOUR",
                        "LAST_DAY",
                        "LOCALTIME",
                        "LOCALTIMESTAMP",
                        "MAKEDATE",
                        "MAKETIME",
                        "MINUTE",
                        "MONTH",
                        "MONTHS_BETWEEN",
                        "NEW_TIME",
                        "NOW",
                        "QUARTER", /* "ROUND", dup */
                        "SEC_TO_TIME",
                        "SECOND",
                        "SUBDATE",
                        "SYS_DATE",
                        "SYS_DATETIME",
                        "SYS_TIME",
                        "SYS_TIMESTAMP",
                        "SYSDATE",
                        "SYSDATETIME",
                        "SYSTIME",
                        "SYSTIMESTAMP",
                        "TIME",
                        "TIME_TO_SEC",
                        "TIMEDIFF",
                        "TIMESTAMP",
                        "TO_DAYS", /* "TRUNC", dup */
                        "TZ_OFFSET",
                        "UNIX_TIMESTAMP",
                        "UTC_DATE",
                        "UTC_TIME",
                        "WEEK",
                        "WEEKDAY",
                        "YEAR",

                        // json
                        "JSON_ARRAY",
                        "JSON_ARRAY_APPEND",
                        "JSON_ARRAY_INSERT",
                        "JSON_CONTAINS",
                        "JSON_CONTAINS_PATH",
                        "JSON_DEPTH",
                        "JSON_EXTRACT",
                        "JSON_INSERT",
                        "JSON_KEYS",
                        "JSON_LENGTH",
                        "JSON_MERGE",
                        "JSON_MERGE_PATCH",
                        "JSON_MERGE_PRESERVE",
                        "JSON_OBJECT",
                        "JSON_PRETTY",
                        "JSON_QUOTE",
                        "JSON_REMOVE",
                        "JSON_REPLACE",
                        "JSON_SEARCH",
                        "JSON_SET",
                        "JSON_TABLE",
                        "JSON_TYPE",
                        "JSON_UNQUOTE",
                        "JSON_VALID",

                        // lob
                        "BFILE_FROM_FILE",
                        "BFILE_LENGTH",
                        "BFILE_TO_BIT",
                        "BIT_TO_BFILE",
                        "BIT_TO_BLOB",
                        "BLOB_FROM_FILE",
                        "BLOB_LENGTH",
                        "BLOB_TO_BIT",
                        "CFILE_FROM_FILE",
                        "CFILE_LENGTH",
                        "CFILE_TO_CHAR",
                        "CHAR_TO_BFILE",
                        "CHAR_TO_BLOB",
                        "CHAR_TO_CFILE",
                        "CHAR_TO_CLOB",
                        "CLOB_FROM_FILE",
                        "CLOB_LENGTH",
                        "CLOB_TO_CHAR",

                        // data type casting
                        "CAST",
                        "COLLECTION_TO_STRING",
                        "DATE_FORMAT",
                        "FORMAT",
                        "STR_TO_DATE",
                        "TIME_FORMAT",
                        "TO_CHAR",
                        "TO_DATE",
                        "TO_DATETIME",
                        "TO_DATETIME_TZ",
                        "TO_NUMBER",
                        "TO_TIME",
                        "TO_TIMESTAMP",
                        "TO_TIMESTAMP_TZ",
                        "UUID_FORMAT",

                        // aggregate and analytic
                        "AVG",
                        "COUNT",
                        "CUME_DIST",
                        "DENSE_RANK",
                        "FIRST_VALUE",
                        "GROUP_CONCAT",
                        "JSON_ARRAYAGG",
                        "JSON_OBJECTAGG",
                        "LAG",
                        "LAST_VALUE",
                        "LEAD",
                        "MAX",
                        "MEDIAN",
                        "MIN",
                        "NTH_VALUE",
                        "NTILE",
                        "PERCENTILE_CONT",
                        "PERCENTILE_DISC",
                        "PERCENT_RANK",
                        "RANK",
                        "ROW_NUMBER",
                        "STDDEV",
                        "STDDEV_POP",
                        "STDDEV_SAMP",
                        "SUM",
                        "VARIANCE",
                        "VAR_POP",
                        "VAR_SAMP",

                        // click counter
                        "DECR",
                        "INCR",

                        // rownum
                        "GROUPBY_NUM",
                        "INST_NUM",
                        "ORDERBY_NUM",
                        "ROWNUM",

                        // information
                        "CHARSET",
                        "COERCIBILITY",
                        "COLLATION",
                        "CURRENT_SCHEMA",
                        "CURRENT_USER",
                        "DATABASE",
                        "DBTIMEZONE",
                        "DEFAULT",
                        "DISK_SIZE",
                        "ESTIMATED_AVG_ROW_LENGTH",
                        "ESTIMATED_DATA_FREE",
                        "ESTIMATED_DATA_LENGTH",
                        "ESTIMATED_TABLE_ROWS",
                        "INDEX_CARDINALITY",
                        "INET_ATON",
                        "INET_NTOA",
                        "LAST_INSERT_ID",
                        "LIST_DBS",
                        "ROW_COUNT",
                        "SCHEMA",
                        "SENSITIVITY_LABEL_GRADE_LEVEL",
                        "SESSIONTIMEZONE",
                        "SYSTEM_USER",
                        "USER",
                        "VERSION",

                        // encryption
                        "MD5",
                        "SHA1",
                        "SHA2",

                        // comparison
                        "COALESCE",
                        "DECODE",
                        "GREATEST",
                        // "IF", -- exclude IF for a syntactic reason
                        "IFNULL",
                        "ISNULL",
                        "LEAST",
                        "NULLIF",
                        "NVL",
                        "NVL2",

                        // others
                        "SLEEP",
                        "SYS_GUID",
                        "UUID");

        for (String s : funcNames) {
            DeclFunc df =
                    new DeclFunc(
                            null, s, null, null, null, true, null, 0,
                            null); // only name is used for builtin functions
            putDeclTo(predefinedSymbols, df.name, df);
        }
    }

    private static void addPredefinedExceptions() {

        List<String> predefinedExceptions =
                Arrays.asList(
                        "$APP_ERROR", // for raise_application_error
                        "CASE_NOT_FOUND",
                        "CURSOR_ALREADY_OPEN",
                        "INVALID_CURSOR",
                        "NO_DATA_FOUND",
                        "PROGRAM_ERROR",
                        "STORAGE_ERROR",
                        "SQL_ERROR",
                        "TOO_MANY_ROWS",
                        "VALUE_ERROR",
                        "ZERO_DIVIDE");

        for (String s : predefinedExceptions) {
            DeclException de = new DeclException(null, s, null);
            putDeclTo(predefinedSymbols, de.name, de);
        }
    }

    static {
        addOperatorDecls();
        addDbmsOutputProcedures();
        addBuiltinFunctions();
        addPredefinedExceptions();
    }

    public static DeclFunc getOperator(
            InstanceStore iStore, List<Coercion> outCoercions, String name, Type... argTypes) {
        return getFuncOverload(iStore, outCoercions, operators, name, argTypes);
    }

    //
    // end of Static
    // -----------------------------------------------------------------------------

    SymbolStack() {
        symbolTableStack.addFirst(predefinedSymbols);
        currSymbolTable =
                new SymbolTable(
                        new Scope(
                                null,
                                null,
                                "unit_1",
                                LEVEL_MAIN)); // for the main procedure/function
        symbolTableStack.addFirst(currSymbolTable);
    }

    int pushSymbolTable(String name, Misc.RoutineType routineType) {

        int level = symbolTableStack.size();
        // this name came from Misc.getNormalizedText (), so it is case-converted the same way
        name = name.toLowerCase(Locale.ROOT);

        String routine;
        if (routineType == null) {
            if (currSymbolTable == null) {
                routineType = null;
                routine = null;
            } else {
                // inherit them from its parent
                routineType = currSymbolTable.scope.routineType;
                routine = currSymbolTable.scope.routine;
            }
        } else {
            routine = name.toUpperCase(Locale.ROOT);
        }

        String block = name + "_" + level;

        currSymbolTable = new SymbolTable(new Scope(routineType, routine, block, level));
        symbolTableStack.addFirst(currSymbolTable);

        return level;
    }

    void popSymbolTable() {
        assert symbolTableStack.size() > 0;
        symbolTableStack.removeFirst();
        currSymbolTable = symbolTableStack.peek();
    }

    int getSize() {
        return symbolTableStack.size();
    }

    Scope getCurrentScope() {
        return currSymbolTable.scope;
    }

    // ----------------------------------------
    //

    // ----------------------------------------
    //

    void putDeclLabel(String name, DeclLabel decl) {
        if (getDeclLabel(name) != null) {
            throw new SemanticError(
                    Misc.getLineColumnOf(decl.ctx), // s061
                    "label " + name + " has already been declared");
        }

        decl.setScope(currSymbolTable.scope);
        currSymbolTable.labels.put(name, decl);
    }

    void putDecl(String name, Decl decl) {
        assert !(decl instanceof DeclLabel);
        putDeclTo(currSymbolTable, name, decl);
    }

    private static void putDeclTo(SymbolTable symbolTable, String name, Decl decl) {
        assert decl != null;

        Map<String, Decl> map = symbolTable.decls;

        if (map.containsKey(name)) {

            Decl old = map.get(name);
            if (decl.givesBodyOf(old)) {
                decl.setScope(symbolTable.scope);
                old.setBodyDecl(decl);
                if (old.isPkgItem) {
                    decl.setPkgItem();
                    if (old.isPkgPublic) {
                        decl.setPkgPublic();
                    }
                }
            } else {
                throw new SemanticError(
                        Misc.getLineColumnOf(decl.ctx), // s062
                        name + " has already been declared in the same scope");
            }
        }

        if (symbolTable.scope.level == LEVEL_MAIN && map.size() == 0) {
            // the first symbol added to the level 1 is the top-level procedure/function being
            // created or replaced

            assert decl instanceof DeclRoutine; // top-level procedure/function
            if (predefinedSymbols.decls.containsKey(name)) {
                throw new SemanticError(
                        Misc.getLineColumnOf(decl.ctx), // s063
                        "procedure/function cannot be created with the same name as a built-in function");
            }
        }

        decl.setScope(symbolTable.scope);
        map.put(name, decl);
    }

    DeclProc getDeclProc(String name) {
        return getDeclProc(name, -1);
    }

    DeclProc getDeclProc(String name, int targetScopeLevel) {
        Decl d = getDecl(name, targetScopeLevel);
        if (d instanceof DeclProc) {
            return (DeclProc) d;
        } else {
            if (d == null) {
                return null;
            } else {
                throw new SemanticError(
                        Misc.getLineColumnOf(d.ctx), // s072
                        name + " is not a procedure but a " + d.kind() + " in this scope");
            }
        }
    }

    DeclFunc getDeclFunc(String name) {
        return getDeclFunc(name, -1);
    }

    DeclFunc getDeclFunc(String name, int targetScopeLevel) {
        Decl d = getDecl(name, targetScopeLevel);
        if (d instanceof DeclFunc) {
            return (DeclFunc) d;
        } else {
            if (d == null) {
                return null;
            } else {
                throw new SemanticError(
                        Misc.getLineColumnOf(d.ctx), // s073
                        name + " is not a function but a " + d.kind() + " in this scope");
            }
        }
    }

    // whether the name is declared in the scope of the level, and not hidden
    boolean isDeclaredAt(String name, int targetScopeLevel) {
        return getDecl(name, targetScopeLevel) != null;
    }

    // the declaration put to the current symbol table in the previsit, whether it is hidden or not
    Decl getPrevisitedDecl(String name) {
        return currSymbolTable.decls.get(name);
    }

    DeclException getDeclException(String name) {
        Decl d = getDecl(name, -1);
        if (d instanceof DeclException) {
            return (DeclException) d;
        } else {
            if (d == null) {
                return null;
            } else {
                throw new SemanticError(
                        Misc.getLineColumnOf(d.ctx), // s074
                        name + " is not an exception but a " + d.kind() + " in this scope");
            }
        }
    }

    DeclLabel getDeclLabel(String name) {
        assert name != null;

        for (SymbolTable t : symbolTableStack) {

            if (t.labels.containsKey(name)) {
                return t.labels.get(name);
            }
        }

        return null;
    }

    // return DeclId or DeclFunc for an identifier expression
    Decl getDeclForIdExpr(String name) {
        Decl d = getDecl(name, -1);
        if (d instanceof DeclId || d instanceof DeclFunc) {
            return d;
        } else {
            if (d == null) {
                return null;
            } else {
                throw new SemanticError(
                        Misc.getLineColumnOf(d.ctx), // s075
                        name
                                + " is neither an identifier nor a function but a "
                                + d.kind()
                                + " in this scope");
            }
        }
    }

    // ----------------------------------------------------
    // Private
    // ----------------------------------------------------

    private SymbolTable currSymbolTable;

    private LinkedList<SymbolTable> symbolTableStack = new LinkedList<>();

    private static void putOperator(String name, DeclFunc df, CoercionScheme cs) {
        putFuncOverload(operators, name, df, cs);
    }

    private static DeclFunc getFuncOverload(
            InstanceStore iStore,
            List<Coercion> outCoercions,
            Map<String, FuncOverloads> map,
            String name,
            Type... argTypes) {

        FuncOverloads overloads = map.get(name);
        if (overloads == null) {
            return null; // TODO: throw?
        } else {
            return overloads.get(iStore, outCoercions, Arrays.asList(argTypes));
        }
    }

    private static void putFuncOverload(
            Map<String, FuncOverloads> map, String name, DeclFunc df, CoercionScheme cs) {

        FuncOverloads overloads = map.get(name);
        if (overloads == null) {
            overloads = new FuncOverloads(name, cs);
            map.put(name, overloads);
        } else {
            assert overloads.coercionScheme == cs;
        }

        df.setScope(predefinedSymbols.scope);
        overloads.put(df);
    }

    private static class SymbolTable {
        final Scope scope;
        final Map<String, Decl> decls = new HashMap<>();
        final Map<String, DeclLabel> labels = new HashMap<>();

        SymbolTable(Scope scope) {
            this.scope = scope;
        }
    }

    private Decl getDecl(String name, int targetScopeLevel) {
        assert name != null;

        for (SymbolTable t : symbolTableStack) {

            if (targetScopeLevel >= 0 && t.scope.level != targetScopeLevel) {
                continue;
            }

            Decl d = t.decls.get(name);
            if (d != null && !d.hidden) {
                return d;
            }
        }

        return null;
    }

    // FuncOverloads class corresponds to operators (+, -, etc) and system provided functions
    // (substr, trim, etc) which can be overloaded for argument types unlike user defined procedures
    // and functions.
    private static class FuncOverloads {

        FuncOverloads(String name, CoercionScheme cs) {
            this.name = name;
            this.coercionScheme = cs;
        }

        void put(DeclFunc decl) {
            List<Type> paramTypes =
                    decl.paramList.nodes.stream()
                            .map(e -> e.typeSpec().type)
                            .collect(Collectors.toList());
            DeclFunc old = overloads.put(paramTypes, decl);
            // system predefined operators and functions must be unique with their names and
            // argument types.
            assert old == null;
        }

        DeclFunc get(InstanceStore iStore, List<Coercion> outCoercions, List<Type> argTypes) {

            List<Type> paramTypes =
                    coercionScheme.getCoercions(iStore, outCoercions, argTypes, name);
            if (paramTypes == null) {
                return null; // no match
            } else {
                assert argTypes.size() == outCoercions.size();
                if (name.equals("opIn")) {
                    // opIn is the only operation that uses variadic parameters
                    Type ty = paramTypes.get(0);
                    paramTypes.clear();
                    paramTypes.add(ty);
                    paramTypes.add(TypeVariadic.getStaticInstance(ty));
                }

                DeclFunc declFunc = overloads.get(paramTypes);
                assert declFunc != null
                        : paramTypes + " do not have a matching version of op " + name;
                return declFunc;
            }
        }

        // ---------------------------------------------------------
        //
        // ---------------------------------------------------------

        private final Map<List<Type>, DeclFunc> overloads =
                new HashMap<>(); // (arg types --> func decl) map
        private final CoercionScheme coercionScheme;
        private final String name;
    }
}

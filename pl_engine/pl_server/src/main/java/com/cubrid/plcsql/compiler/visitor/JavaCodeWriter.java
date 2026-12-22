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

package com.cubrid.plcsql.compiler.visitor;

import com.cubrid.plcsql.compiler.Coercion;
import com.cubrid.plcsql.compiler.InstanceStore;
import com.cubrid.plcsql.compiler.Misc;
import com.cubrid.plcsql.compiler.SymbolStack;
import com.cubrid.plcsql.compiler.ast.*;
import com.cubrid.plcsql.compiler.ast.loopOpt.*;
import com.cubrid.plcsql.compiler.type.Type;
import com.cubrid.plcsql.compiler.type.TypeNumeric;
import com.cubrid.plcsql.compiler.type.TypeRecord;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedList;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.stream.Collectors;
import org.antlr.v4.runtime.ParserRuleContext;
import org.apache.commons.text.StringEscapeUtils;

public class JavaCodeWriter extends AstVisitor<JavaCodeWriter.CodeToResolve> {

    public static final String JAVA_PKG_OF_GENERATED = "com.cubrid.plcsql.generated";

    public final String unitOwner;

    private final InstanceStore iStore;
    // lines before the code of the user. The markers are moved up by it when the class is loaded.
    private final int lineOffset;

    private Set<String> javaTypesUsed = new HashSet<>();

    private String unitClassName;

    // assignments of the initial values of the package variables/constants, in their declaration
    // order. They run after all the variable holders are created, so that a variable read before
    // its initialization (e.g. by a function called in an earlier initial value) is NULL.
    private CodeTemplateList pkgClassInits;

    private String getModifier(Decl decl) {
        if (decl.isPkgItem) {

            if (decl.isPkgPublic) {
                // stored procedures/functions
                // package spec items and their implementations in the package body
                return "public static ";
            } else {
                // package body items which do not implement a package spec item
                return "static ";
            }
        } else {
            return "";
        }
    }

    private String getJavaCodeOfType(TypeSpec tySpec) {
        return getJavaCodeOfType(tySpec.type);
    }

    private String getJavaCodeOfType(Type type) {
        javaTypesUsed.add(type.fullJavaType);
        return type.javaCode;
    }

    // Maps the generated Java class name of each directly-referenced PL/CSQL routine/package to a
    // slot in authChecked of a DirectCallCache. A call site sets its slot once its runtime
    // EXECUTE check has passed, so the check is performed only once per activation.
    private final Map<String, Integer> authCheckedIndex;
    private final Map<String, Integer> methodIndex;

    public JavaCodeWriter(
            InstanceStore iStore,
            Map<String, Integer> authCheckedIndex,
            Map<String, Integer> methodIndex,
            String unitOwner,
            int lineOffset) {
        this.iStore = iStore;
        this.authCheckedIndex = authCheckedIndex;
        this.methodIndex = methodIndex;
        this.unitOwner = unitOwner;
        this.lineOffset = lineOffset;
    }

    // Per-activation cache of what a direct call needs (SpLib.DirectCallCache), in two slot spaces.
    //
    //   class slot (authCheckedIndex, one per directly-referenced class)
    //     authChecked - has the runtime EXECUTE check already passed? A false element means 'not
    //                   checked yet', not 'not authorized': a failed check throws.
    //     ownerName   - the target's owner, to switch the execution rights to unless it is ours
    //     targetClass - the class currently holding the target, as the relay resolves it
    //
    //   method slot (methodIndex, one per directly-referenced method)
    //     method      - the reflected method in targetClass. A package class holds several
    //                   routines, hence a slot space finer than the class one.
    //
    // The cache is not a static member of the unit class, which the activations in the parallel
    // workers of a session would share (they share the class loader). Instead,
    //   - the SP and every public package member have two versions of method (see
    //     tmplEntryMethod): the entry version, called from outside the unit, creates one, so the
    //     cache lives for a single activation from outside: a grant change is picked up on the
    //     next call. The internal version takes it as its first parameter dcc,
    //   - a private package member takes it as its first parameter dcc,
    //   - a call in the unit to the routines above passes the caller's one,
    //   - local routines see the dcc of the enclosing method,
    //   - the initial values of package variables/constants and the package initializer, which
    //     run in the class initialization, use the static dccInit. The JVM initializes a class
    //     only once, so no two activations share it.
    // None of them is emitted when the unit has no direct calls.
    private boolean hasDirectCalls() {
        assert !authCheckedIndex.isEmpty() || methodIndex.isEmpty();
        return !authCheckedIndex.isEmpty();
    }

    // name of the variable that holds the cache in the code being generated
    private String dccVar = "dcc";

    private String getDirectCallCacheAlloc() {
        return "new DirectCallCache(" + authCheckedIndex.size() + ", " + methodIndex.size() + ")";
    }

    private Object getDirectCallCacheInitDecl() {
        if (!hasDirectCalls()) {
            return "";
        }
        return "private static DirectCallCache dccInit = " + getDirectCallCacheAlloc() + ";";
    }

    // placed after all the static initialization code of a package
    private Object getDirectCallCacheInitRelease() {
        if (!hasDirectCalls()) {
            return "";
        }
        return new String[] {
            "static {", "  dccInit = null; // not to keep the classes it refers to reachable", "}"
        };
    }

    // whether a call to the routine in the unit passes the caller's cache: true for the static
    // members of the unit class, that is, package members and the SP itself
    private boolean takesDirectCallCache(DeclRoutine decl) {
        return (decl.isPkgItem || decl.scope.level == SymbolStack.LEVEL_MAIN) && hasDirectCalls();
    }

    // the parameter dcc of a private package member or of an internal version
    private String getDirectCallCacheParam(DeclRoutine decl) {
        if (!takesDirectCallCache(decl)) {
            return "";
        }
        return Misc.isEmpty(decl.paramList) ? "DirectCallCache dcc" : "DirectCallCache dcc,";
    }

    // the arguments of a call in the unit, with the one for the parameter dcc if any
    private String getLocalCallArgs(DeclRoutine decl, String args) {
        if (isImplNotGiven(decl)) {
            return ""; // implNotGiven() (see getLocalCallee)
        }
        if (!takesDirectCallCache(decl)) {
            return args;
        }
        return Misc.isEmptyStr(args) ? dccVar : (dccVar + ", " + args);
    }

    // Statements guarding a direct call site: on first reach, perform the runtime EXECUTE check and
    // mark the slot as checked. Only called for a PL/CSQL target (the callers branch on
    // targetClass), so every direct call site gets a guard. A Java SP does not come here: it keeps
    // the SQL CALL path, which is checked server-side on each call.
    private Object getAuthCheckCode(String targetClass, String uniqueName) {
        assert uniqueName != null && !uniqueName.isEmpty();
        Integer slot = authCheckedIndex.get(targetClass);
        assert slot != null;
        return new String[] {
            "if (!" + dccVar + ".authChecked[" + slot + "]) {",
            // checkExecuteAuthorization() gives the name in the form the server stores it
            // especially, in uppercase. It also sets targetClass[slot].
            "  "
                    + dccVar
                    + ".ownerName["
                    + slot
                    + "] = checkExecuteAuthorization(\""
                    + uniqueName
                    + "\", \""
                    + targetClass
                    + "\", "
                    + dccVar
                    + ".targetClass, "
                    + slot
                    + ");",
            "  " + dccVar + ".authChecked[" + slot + "] = true;",
            "}"
        };
    }

    private int getTargetClassSlot(String targetClass) {
        Integer slot = authCheckedIndex.get(targetClass);
        assert slot != null;
        return slot;
    }

    private int getMethodSlot(String targetClass, String uniqueName) {
        Integer slot = methodIndex.get(Misc.methodKey(targetClass, uniqueName));
        assert slot != null;
        return slot;
    }

    public String buildCodeLines(Unit unit) {

        javaTypesUsed.add("com.cubrid.jsp.Server");
        javaTypesUsed.add("com.cubrid.jsp.jdbc.CUBRIDServerSideJDBCErrorCode");
        javaTypesUsed.add("com.cubrid.plcsql.predefined.PlcsqlRuntimeError");
        javaTypesUsed.add("java.util.List");

        // Java code of ExprGlobalFuncCall and StmtGlobalProcCall may or may not use SQL execution
        // on DB server.
        // Currently, however, they are conservatively considered as SqlUses in ParseTreeConverter.
        // TODO: refine the logic of judging ExprGlobalFuncCall and StmtGlobalProcCall to be SqlUses
        // in ParseTreeConverter
        // and add "java.sql.*" only when unit.connectionRequired is true.
        javaTypesUsed.add("java.sql.*");

        unitClassName = unit.getClassName();
        CodeToResolve ctr = visit(unit);

        List<String> codeLines = new ArrayList<>(); // no LinkedList : frequent access by indexes
        StringBuilder codeRangeMarkers = new StringBuilder();
        ctr.resolve(0, codeLines, codeRangeMarkers);

        // Without an offset, the class calls the method with one argument, as before.
        // So the class of a procedure of a user also loads on a PL server without the offset.
        String offsetArg = (lineOffset == 0) ? "" : ", " + lineOffset;
        String crmlDef =
                "  private static List<CodeRangeMarker> codeRangeMarkerList = buildCodeRangeMarkerList("
                        + getStringExpr(codeRangeMarkers)
                        + offsetArg
                        + ");";
        int i;
        for (i = 0; i < codeLines.size(); i++) {
            if (codeLines.get(i).startsWith("public class ")) {
                // replace the next line with the CRML definition
                codeLines.set(i + 1, crmlDef);
                break;
            }
        }
        assert i < codeLines.size();

        return String.join("\n", codeLines);
    }

    // the maximum length of a string constant in the generated Java code
    private static final int MAX_STRING_CONSTANT_LEN = 65534; // javac takes less than 65535

    // Java expression of an ASCII string which can be longer than a string constant. It must be in
    // a single line not to change the line numbers, and must not be a constant expression, which
    // javac would fold into one constant.
    private static String getStringExpr(CharSequence s) {
        int len = s.length();
        if (len <= MAX_STRING_CONSTANT_LEN) {
            return "\"" + s + "\"";
        }

        StringBuilder sbuf = new StringBuilder("String.join(\"\"");
        for (int i = 0; i < len; i += MAX_STRING_CONSTANT_LEN) {
            sbuf.append(", \"");
            sbuf.append(s, i, Math.min(i + MAX_STRING_CONSTANT_LEN, len));
            sbuf.append('"');
        }
        return sbuf.append(')').toString();
    }

    // -----------------------------------------------------------------

    @Override
    public <E extends AstNode> CodeTemplateList visitNodeList(NodeList<E> nodeList) {
        CodeTemplateList list = new CodeTemplateList();
        for (E e : nodeList.nodes) {
            list.addElement((CodeTemplate) visit(e));
        }
        return list;
    }

    // -----------------------------------------------------------------
    // UnitPkg
    //

    private static final String[] strGetConn =
            new String[] {
                "private static final Connection conn;",
                "static {",
                "  try {",
                "    conn = DriverManager.getConnection(\"jdbc:default:connection::\");",
                "  } catch (SQLException e) {",
                "    throw new ExceptionInInitializerError(e);",
                "  }",
                "}"
            };

    // the package initialization: the initial values of the package variables/constants, and the
    // call to initPkg() if the package has an initializer
    private static final String[] tmplPkgClassInitUnmarked =
            new String[] {"static {", "  %'+INITS'%", "}"};

    // The package initialization calls the server, and a call through the server runs in another
    // thread. Mark the initialization so that such a call coming back to the package fails instead
    // of waiting for the initialization to end (see SpLib.checkExecuteAuthorization).
    private static final String[] tmplPkgClassInitMarked =
            new String[] {
                "static {",
                "  beginPkgInit(%'CLASS-NAME'%.class);",
                "  try {",
                "    %'+INITS'%",
                "  } finally {",
                "    endPkgInit(%'CLASS-NAME'%.class);",
                "  }",
                "}"
            };

    private static final String[] tmplPkgInitBlockWrapper =
            new String[] {
                // a method, not the static block itself, so that it can have a RETURN statement
                "private static void initPkg() {",
                "  Long[] sql_rowcount = new Long[] { null };",
                "  %'+BODY'%",
                "}"
            };

    private static final String[] tmplPkgUnit =
            new String[] {
                "package %'PACKAGE'%;",
                "%'+IMPORTS'%",
                "import static com.cubrid.plcsql.predefined.sp.SpLib.*;",
                "public class %'CLASS-NAME'% {",
                "  // line for codeRangeMarkerList definition",
                "  %'+GET-CONNECTION'%",
                "  %'+DCC-INIT-DECL'%",
                "  %'+DECLARATIONS'%",
                "  %'+PKG-CLASS-INIT'%",
                "  %'+OPT-PKG-INIT-BLOCK-WRAPPER'%",
                "  %'+DCC-INIT-RELEASE'%",
                "  %'+RECORD-DEFS'%",
                "  %'+RECORD-ASSIGN-FUNCS'%",
                "}"
            };

    private String[] getRecordDefs() {
        List<String> lines = new LinkedList<>();
        for (TypeRecord rec : iStore.typeRecord.values()) {
            lines.addAll(getRecordDeclCode(rec));
        }
        return lines.toArray(DUMMY_STRING_ARRAY);
    }

    // get all Java code of record-to-record coercion functions
    private String[] getRecordAssignFuncs() {
        List<String> lines = new LinkedList<>();
        lines.addAll(Coercion.RecordToRecord.getAllJavaCode(iStore));
        return lines.toArray(DUMMY_STRING_ARRAY);
    }

    private String[] getImportsArray() {
        List<String> lines = new LinkedList<>();
        for (String javaType : javaTypesUsed) {
            if ("com.cubrid.plcsql.predefined.sp.SpLib.Query".equals(javaType)) {
                // no need to import Cursor now
            } else if (javaType.startsWith("java.lang.") && javaType.lastIndexOf('.') == 9) {
                // no need to import java.lang.*;
            } else if (javaType.startsWith("Null")) {
                // NULL type is not a java type but an internal type for convenience in
                // typechecking.
            } else if (javaType.startsWith("$Record_")) {
                // no need to import record types: they are defined in the generated Java code
            } else {
                lines.add("import " + javaType + ";");
            }
        }
        return lines.toArray(DUMMY_STRING_ARRAY);
    }

    // whether the package spec has a PARALLEL_ENABLE function
    private static boolean hasPublicParallelEnable(DeclPackage pkg) {
        for (Decl d : pkg.pkgItems.nodes) {
            if (d instanceof DeclRoutine
                    && d.isPkgPublic
                    && (((DeclRoutine) d).directive & DeclRoutine.DIRECTIVE_PARALLEL_ENABLE) != 0) {
                return true;
            }
        }
        return false;
    }

    @Override
    public CodeToResolve visitUnitPkg(UnitPkg node) {

        pkgClassInits = new CodeTemplateList();
        CodeToResolve pkgItemsCode = visitNodeList(node.pkg.pkgItems);

        Object pkgInitBlockWrapper;
        if (node.pkg.initializer == null) {
            pkgInitBlockWrapper = "";
        } else {
            dccVar = "dccInit"; // runs in the class initialization
            CodeToResolve initBody = visitBody(node.pkg.initializer);

            // the package initializer is treated as a top level routine: see visitDeclRoutine()
            Set<SqlUse> loopOptimizableSqlUses =
                    node.pkg.pkgInitSqlUses.stream()
                            .filter(n -> n.reachableFromLoop())
                            .collect(Collectors.toSet());
            if (!loopOptimizableSqlUses.isEmpty()) {
                initBody = wrapWithStmtDeclareAndClose(loopOptimizableSqlUses, initBody);
            }

            pkgInitBlockWrapper =
                    new CodeTemplate(
                            "package initializer",
                            Misc.UNKNOWN_LINE_COLUMN,
                            tmplPkgInitBlockWrapper,
                            "%'+BODY'%",
                            initBody);
            dccVar = "dcc";

            pkgClassInits.addElement(
                    new CodeTemplate(
                            "package initializer call", Misc.UNKNOWN_LINE_COLUMN, "initPkg();"));
        }

        Object pkgClassInitCode;
        if (pkgClassInits.elements.isEmpty()) {
            pkgClassInitCode = "";
        } else if (hasPublicParallelEnable(node.pkg)) {
            // the initialization cannot call the server: see
            // ParseTreeConverter.isPkgInitUnderParallelEnable.
            // Leave a class being initialized to JVM, which makes the parallel workers using it
            // wait.
            pkgClassInitCode =
                    new CodeTemplate(
                            "package initialization",
                            Misc.UNKNOWN_LINE_COLUMN,
                            tmplPkgClassInitUnmarked,
                            "%'+INITS'%",
                            pkgClassInits);
        } else {
            pkgClassInitCode =
                    new CodeTemplate(
                            "package initialization",
                            Misc.UNKNOWN_LINE_COLUMN,
                            tmplPkgClassInitMarked,
                            "%'CLASS-NAME'%",
                            node.getClassName(),
                            "%'+INITS'%",
                            pkgClassInits);
        }

        String[] recordDefs = getRecordDefs();
        String[] recordAssignFuncs = getRecordAssignFuncs();

        // imports
        // CAUTION: importsArray must be made after visiting all the subnodes of this UnitPkg
        // because javaTypesUsed,
        //  which is the set of Java types to appear in the generated Java code, is built while
        // visiting the submodes
        String[] importsArray = getImportsArray();

        return new CodeTemplate(
                "UnitPkg",
                new int[] {1, 1},
                tmplPkgUnit,
                "%'PACKAGE'%",
                JAVA_PKG_OF_GENERATED,
                "%'+IMPORTS'%",
                importsArray,
                "%'CLASS-NAME'%",
                node.getClassName(),
                "%'+GET-CONNECTION'%",
                node.connectionRequired ? strGetConn : "",
                "%'+DCC-INIT-DECL'%",
                getDirectCallCacheInitDecl(),
                "%'+DECLARATIONS'%",
                pkgItemsCode,
                "%'+PKG-CLASS-INIT'%",
                pkgClassInitCode,
                "%'+OPT-PKG-INIT-BLOCK-WRAPPER'%",
                pkgInitBlockWrapper,
                "%'+DCC-INIT-RELEASE'%",
                getDirectCallCacheInitRelease(),
                "%'+RECORD-DEFS'%",
                recordDefs,
                "%'+RECORD-ASSIGN-FUNCS'%",
                recordAssignFuncs);
    }

    // -----------------------------------------------------------------
    // UnitSp
    //

    private static final String[] tmplMainUserCode =
            new String[] {
                "Long[] sql_rowcount = new Long[] { null };",
                "%'+NULLIFY-OUT-PARAMETERS'%",
                "%'+CHECK-INOUT-PARAMETERS'%",
                "%'+DECL-CLASS'%",
                "%'+BODY'%"
            };

    private static final String[] tmplSpUnit =
            new String[] {
                "package %'PACKAGE'%;",
                "%'+IMPORTS'%",
                "import static com.cubrid.plcsql.predefined.sp.SpLib.*;",
                "public class %'CLASS-NAME'% {",
                "  // line for codeRangeMarkerList definition",
                "  %'+GET-CONNECTION'%",
                "  %'+METHODS'%",
                "  %'+RECORD-DEFS'%",
                "  %'+RECORD-ASSIGN-FUNCS'%",
                "}"
            };

    @Override
    public CodeToResolve visitUnitSp(UnitSp node) {

        assert node.routine.sqlUsesOfTopLevel != null;
        CodeToResolve methods =
                getEntryMethod(
                        "public static ", node.routine, getRoutineUserCode(node.routine, true));

        String[] recordDefs = getRecordDefs();
        String[] recordAssignFuncs = getRecordAssignFuncs();

        // imports
        // CAUTION: importsArray must be made after visiting all the subnodes of this UnitSp
        // because javaTypesUsed,
        //  which is the set of Java types to appear in the generated Java code, is built while
        // visiting the submodes
        String[] importsArray = getImportsArray();

        return new CodeTemplate(
                "UnitSp",
                new int[] {1, 1},
                tmplSpUnit,
                "%'+METHODS'%",
                methods,
                "%'PACKAGE'%",
                JAVA_PKG_OF_GENERATED,
                "%'+IMPORTS'%",
                importsArray,
                "%'CLASS-NAME'%",
                node.getClassName(),
                "%'+GET-CONNECTION'%",
                node.connectionRequired ? strGetConn : "",
                "%'+RECORD-DEFS'%",
                recordDefs,
                "%'+RECORD-ASSIGN-FUNCS'%",
                recordAssignFuncs);
    }

    // -----------------------------------------------------------------
    // Routine (Procedure, Function)
    //

    private static final String[] tmplDeclRoutine =
            new String[] {
                "%'MODIFIER'%%'RETURN-TYPE'% %'METHOD-NAME'%(%'DCC-PARAM'%",
                "    %'+PARAMETERS'%",
                "  ) {",
                "  %'+ROUTINE-USER-CODE'%",
                "}"
            };

    // A call in the unit does not call it but implNotGiven() (see getLocalCallee). Hence, no
    // internal version.
    private static final String[] tmplDeclRoutineWithoutBody =
            new String[] {
                "%'MODIFIER'%%'RETURN-TYPE'% %'METHOD-NAME'%(",
                "    %'+PARAMETERS'%",
                "  ) {",
                "  throw new IMPL_NOT_GIVEN();",
                "}"
            };

    // The method of the SP or a public package member, which is called from outside the unit,
    // that is, through the server or by a direct call from another unit. It puts the position in
    // the PL/CSQL code into an exception thrown out of the routine.
    // When the unit has direct calls, its user code is in the internal version, which takes the
    // cache of the direct calls as its first parameter. Then, the entry version calls it with a
    // new cache, and a call in the unit calls it with the caller's cache.
    private static final String[] tmplEntryMethod =
            new String[] {
                "%'MODIFIER'%%'RETURN-TYPE'% %'METHOD-NAME'%(",
                "    %'+PARAMETERS'%",
                "  ) {",
                "  try {",
                "    %'+USER-CODE'%",
                // exceptions that escaped from the exception handlers of the body
                "  } catch (PlcsqlRuntimeError e) {",
                "    int[] pos = getPlcLineColumn(codeRangeMarkerList, e, \"%'CLASS-NAME'%.java\");",
                "    throw e.setPlcLineColumn(pos);",
                // exceptions raised in an exception handler
                "  } catch (OutOfMemoryError e) {",
                "    Server.log(e);",
                "    int[] pos = getPlcLineColumn(codeRangeMarkerList, e, \"%'CLASS-NAME'%.java\");",
                "    throw new STORAGE_ERROR().setPlcLineColumn(pos);",
                "  } catch (StackOverflowError e) {",
                "    Server.log(e);",
                "    int[] pos = getPlcLineColumn(codeRangeMarkerList, e, \"%'CLASS-NAME'%.java\");",
                "    throw new PROGRAM_ERROR(\"stack overflow\").setPlcLineColumn(pos);",
                "  } catch (ClassCastException e) {",
                "    Server.log(e);",
                "    int[] pos = getPlcLineColumn(codeRangeMarkerList, e, \"%'CLASS-NAME'%.java\");",
                "    throw new PROGRAM_ERROR(\"type of a value does not match the one known at compile time"
                        + " (hint: try recompiling this stored procedure)\").setPlcLineColumn(pos);",
                "  } catch (Throwable e) {",
                "    Server.log(e);",
                "    int[] pos = getPlcLineColumn(codeRangeMarkerList, e, \"%'CLASS-NAME'%.java\");",
                "    throw new PROGRAM_ERROR().setPlcLineColumn(pos);",
                "  }",
                "}",
                "%'+INTERNAL-METHOD'%"
            };

    private Object getParamsCode(DeclRoutine routine) {
        return Misc.isEmpty(routine.paramList)
                ? ""
                : visitNodeList(routine.paramList).setDelimiter(",");
    }

    private CodeToResolve getEntryMethod(
            String modifier, DeclRoutine routine, CodeToResolve userCode) {

        String retType =
                routine.retTypeSpec == null ? "void" : getJavaCodeOfType(routine.retTypeSpec);

        Object entryCode;
        Object internalMethod;
        if (hasDirectCalls()) {
            String args =
                    routine.paramList.nodes.stream()
                            .map(p -> ", " + p.name)
                            .collect(Collectors.joining());
            entryCode =
                    String.format(
                            "%s%s(%s%s);",
                            routine.retTypeSpec == null ? "" : "return ",
                            routine.name,
                            getDirectCallCacheAlloc(),
                            args);
            internalMethod =
                    new CodeTemplate(
                            "internal method",
                            Misc.UNKNOWN_LINE_COLUMN,
                            tmplDeclRoutine,
                            "%'MODIFIER'%",
                            "static ",
                            "%'DCC-PARAM'%",
                            getDirectCallCacheParam(routine),
                            "%'RETURN-TYPE'%",
                            retType,
                            "%'+PARAMETERS'%",
                            getParamsCode(routine),
                            "%'+ROUTINE-USER-CODE'%",
                            userCode,
                            "%'METHOD-NAME'%",
                            routine.name);
        } else {
            entryCode = userCode;
            internalMethod = "";
        }

        return new CodeTemplate(
                "entry method",
                Misc.UNKNOWN_LINE_COLUMN,
                tmplEntryMethod,
                "%'MODIFIER'%",
                modifier,
                "%'RETURN-TYPE'%",
                retType,
                "%'METHOD-NAME'%",
                routine.name,
                "%'+PARAMETERS'%",
                getParamsCode(routine),
                "%'+USER-CODE'%",
                entryCode,
                "%'+INTERNAL-METHOD'%",
                internalMethod,
                "%'CLASS-NAME'%",
                unitClassName);
    }

    // the user code of a routine with its body: a stored procedure/function, a package routine, or
    // a local routine
    private CodeToResolve getRoutineUserCode(DeclRoutine routine, boolean checkInoutParams) {

        // declarations
        Object codeDeclClass =
                routine.decls == null
                        ? ""
                        : new CodeTemplate(
                                "DeclClass of Routine",
                                Misc.UNKNOWN_LINE_COLUMN,
                                tmplDeclBlock,
                                "%'BLOCK'%",
                                routine.getDeclBlockName(),
                                "%'+DECLARATIONS'%",
                                visitNodeList(routine.decls));

        CodeToResolve routineUserCode =
                new CodeTemplate(
                        "routine user code",
                        Misc.UNKNOWN_LINE_COLUMN,
                        tmplMainUserCode,
                        "%'+NULLIFY-OUT-PARAMETERS'%",
                        getNullifyOutParamCode(routine.paramList),
                        "%'+CHECK-INOUT-PARAMETERS'%",
                        // range-check incoming IN OUT NUMERIC parameters
                        checkInoutParams ? getCheckInoutParamCode(routine.paramList) : "",
                        "%'+DECL-CLASS'%",
                        codeDeclClass,
                        "%'+BODY'%",
                        visitBody(routine.body));

        if (routine.sqlUsesOfTopLevel != null) {
            Set<SqlUse> loopOptimizableSqlUses =
                    routine.sqlUsesOfTopLevel.stream()
                            .filter(n -> n.reachableFromLoop())
                            .collect(Collectors.toSet());
            if (!loopOptimizableSqlUses.isEmpty()) {
                routineUserCode =
                        wrapWithStmtDeclareAndClose(loopOptimizableSqlUses, routineUserCode);
            }
        }

        return routineUserCode;
    }

    private CodeToResolve visitDeclRoutine(DeclRoutine node) {

        if (node.codeGenDone) {
            return getEmptyCode();
        }

        if (node.body == null) {
            if (node.bodyDecl == null) {
                return new CodeTemplate(
                        "DeclRoutine",
                        Misc.UNKNOWN_LINE_COLUMN,
                        tmplDeclRoutineWithoutBody,
                        "%'MODIFIER'%",
                        getModifier(node),
                        "%'RETURN-TYPE'%",
                        node.retTypeSpec == null ? "void" : getJavaCodeOfType(node.retTypeSpec),
                        "%'+PARAMETERS'%",
                        visitNodeList(node.paramList).setDelimiter(","),
                        "%'METHOD-NAME'%",
                        node.name);
            } else {
                // code gen for body must be done at the position of its package spec counterpart
                // because the order matters in the initialization of static members of Java class
                // unlike non-static ones
                CodeToResolve ret = visitDeclRoutine((DeclRoutine) node.bodyDecl);
                node.bodyDecl.codeGenDone = true;
                return ret;
            }
        } else {

            assert node.paramList != null;

            CodeToResolve routineUserCode = getRoutineUserCode(node, node.isPkgPublic);

            if (node.isPkgPublic) {
                return getEntryMethod(getModifier(node), node, routineUserCode);
            }

            return new CodeTemplate(
                    "DeclRoutine",
                    Misc.UNKNOWN_LINE_COLUMN,
                    tmplDeclRoutine,
                    "%'MODIFIER'%",
                    getModifier(node),
                    "%'DCC-PARAM'%",
                    getDirectCallCacheParam(node),
                    "%'RETURN-TYPE'%",
                    node.retTypeSpec == null ? "void" : getJavaCodeOfType(node.retTypeSpec),
                    "%'+PARAMETERS'%",
                    visitNodeList(node.paramList).setDelimiter(","),
                    "%'+ROUTINE-USER-CODE'%",
                    routineUserCode,
                    "%'METHOD-NAME'%",
                    node.name);
        }
    }

    @Override
    public CodeToResolve visitDeclFunc(DeclFunc node) {
        return visitDeclRoutine(node);
    }

    @Override
    public CodeToResolve visitDeclProc(DeclProc node) {
        return visitDeclRoutine(node);
    }

    @Override
    public CodeToResolve visitDeclPackage(DeclPackage node) {
        // TODO package
        assert false;
        return null;
    }

    @Override
    public CodeToResolve visitDeclParamIn(DeclParamIn node) {
        String code = String.format("%s %s", getJavaCodeOfType(node.typeSpec), node.name);
        return new CodeTemplate("DeclParamIn", Misc.UNKNOWN_LINE_COLUMN, code);
    }

    @Override
    public CodeToResolve visitDeclParamOut(DeclParamOut node) {
        String code = String.format("%s[] %s", getJavaCodeOfType(node.typeSpec), node.name);
        return new CodeTemplate("DeclParamOut", Misc.UNKNOWN_LINE_COLUMN, code);
    }

    // -----------------------------------------------------------------
    // DeclVar
    //

    private static final String[] tmplNotNullVar =
            new String[] {
                "%'TYPE'%[] %'NAME'% = new %'TYPE'%[] { checkNotNull(",
                "  %'+VAL'%, \"NOT NULL constraint violated\") };"
            };
    private static final String[] tmplNullableVar =
            new String[] {"%'TYPE'%[] %'NAME'% = new %'TYPE'%[] {", "  %'+VAL'%", "};"};

    @Override
    public CodeToResolve visitDeclVar(DeclVar node) {

        Type ty = node.typeSpec.type;
        String tyJava = getJavaCodeOfType(ty);
        String name = Misc.getJavaName(node.name);
        if (node.val == null || node.isPkgItem) {

            if (node.val != null) {
                addPkgVarInit(node, name + "[0]", node.notNull, node.val);
            }

            String code;
            if (ty instanceof TypeRecord) {
                code =
                        getModifier(node)
                                + String.format(
                                        "%1$s[] %2$s = new %1$s[] { new %1$s() };", tyJava, name);
            } else {
                code =
                        getModifier(node)
                                + String.format("%1$s[] %2$s = new %1$s[] { null };", tyJava, name);
            }
            return new CodeTemplate("DeclVar", Misc.UNKNOWN_LINE_COLUMN, code);
        } else {
            return new CodeTemplate(
                    "DeclVar",
                    node.notNull ? Misc.getLineColumnOf(node.ctx) : Misc.UNKNOWN_LINE_COLUMN,
                    node.notNull ? tmplNotNullVar : tmplNullableVar,
                    "%'TYPE'%",
                    tyJava,
                    "%'NAME'%",
                    name,
                    "%'+VAL'%",
                    visit(node.val));
        }
    }

    // -----------------------------------------------------------------
    // DeclConst
    //

    private static final String[] tmplNotNullConst =
            new String[] {
                "final %'TYPE'% %'NAME'% = checkNotNull(",
                "  %'+VAL'%, \"NOT NULL constraint violated\");"
            };
    private static final String[] tmplNullableConst =
            new String[] {"final %'TYPE'% %'NAME'% =", "  %'+VAL'%;"};

    @Override
    public CodeToResolve visitDeclConst(DeclConst node) {

        if (node.isPkgItem) {
            addPkgVarInit(node, node.name, node.notNull, node.val);
            String code =
                    getModifier(node)
                            + String.format(
                                    "final %s %s;", getJavaCodeOfType(node.typeSpec), node.name);
            return new CodeTemplate("DeclConst", Misc.UNKNOWN_LINE_COLUMN, code);
        }

        return new CodeTemplate(
                "DeclConst",
                node.notNull ? Misc.getLineColumnOf(node.ctx) : Misc.UNKNOWN_LINE_COLUMN,
                node.notNull ? tmplNotNullConst : tmplNullableConst,
                "%'TYPE'%",
                getJavaCodeOfType(node.typeSpec),
                "%'NAME'%",
                node.name,
                "%'+VAL'%",
                visit(node.val));
    }

    private static final String[] tmplNotNullPkgVarInit =
            new String[] {
                "%'TARGET'% = checkNotNull(", "  %'+VAL'%, \"NOT NULL constraint violated\");"
            };
    private static final String[] tmplNullablePkgVarInit =
            new String[] {"%'TARGET'% =", "  %'+VAL'%;"};

    private void addPkgVarInit(Decl decl, String target, boolean notNull, Expr val) {

        // the initial value of a package variable/constant is evaluated in the class initialization
        dccVar = "dccInit";
        CodeToResolve valCode = visit(val);
        dccVar = "dcc";

        pkgClassInits.addElement(
                new CodeTemplate(
                        "PkgVarInit",
                        notNull ? Misc.getLineColumnOf(decl.ctx) : Misc.UNKNOWN_LINE_COLUMN,
                        notNull ? tmplNotNullPkgVarInit : tmplNullablePkgVarInit,
                        "%'TARGET'%",
                        target,
                        "%'+VAL'%",
                        valCode));
    }

    @Override
    public CodeToResolve visitDeclCursor(DeclCursor node) {

        if (node.codeGenDone) {
            return getEmptyCode();
        }

        if (node.staticSql == null) {

            if (node.bodyDecl == null) {
                String code =
                        getModifier(node)
                                + String.format(
                                        "final Query %s = new QueryUnimplemented();", node.name);
                return new CodeTemplate("DeclCursor", Misc.UNKNOWN_LINE_COLUMN, code);
            } else {
                // code gen for body must be done at the position of its package spec counterpart
                // because the order matters in the initialization of static members of Java class
                // unlike non-static ones
                CodeToResolve ret = visitDeclCursor((DeclCursor) node.bodyDecl);
                node.bodyDecl.codeGenDone = true;
                return ret;
            }
        } else {

            String code =
                    getModifier(node)
                            + String.format(
                                    "final Query %s = new Query(\"%s\", false); // param-ref-counts:%s, param-num-of-host-expr:%s",
                                    node.name,
                                    StringEscapeUtils.escapeJava(node.staticSql.rewritten),
                                    Arrays.toString(node.paramRefCounts),
                                    Arrays.toString(node.paramNumOfHostExpr));
            return new CodeTemplate("DeclCursor", Misc.UNKNOWN_LINE_COLUMN, code);
        }
    }

    @Override
    public CodeToResolve visitDeclLabel(DeclLabel node) {
        throw new RuntimeException("unreachable");
    }

    @Override
    public CodeToResolve visitDeclException(DeclException node) {
        String code = getModifier(node) + "class " + node.name + " extends $APP_ERROR {}";
        return new CodeTemplate("DeclException", Misc.UNKNOWN_LINE_COLUMN, code);
    }

    // -------------------------------------------------------------------------
    // ExprBetween
    //

    private static String[] tmplExprBetween =
            new String[] {
                "opBetween%'OP-EXTENSION'%(",
                "  %'+TARGET'%,",
                "  %'+LOWER-BOUND'%,",
                "  %'+UPPER-BOUND'%",
                ")"
            };

    @Override
    public CodeToResolve visitExprBetween(ExprBetween node) {
        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprBetween",
                        Misc.getLineColumnOf(node.ctx),
                        tmplExprBetween,
                        "%'OP-EXTENSION'%",
                        node.opExtension,
                        "%'+TARGET'%",
                        visit(node.target),
                        "%'+LOWER-BOUND'%",
                        visit(node.lowerBound),
                        "%'+UPPER-BOUND'%",
                        visit(node.upperBound));

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprBinaryOp
    //

    private static String[] tmplExprBinaryOp =
            new String[] {
                "%'OPT-NEGATE'%op%'OPERATION'%%'OP-EXTENSION'%(",
                "  %'+LEFT-OPERAND'%,",
                "  %'+RIGHT-OPERAND'%",
                ")"
            };

    @Override
    public CodeToResolve visitExprBinaryOp(ExprBinaryOp node) {

        CodeTemplate tmpl;
        if (node.recordTypeOfOperands == null) {
            tmpl =
                    new CodeTemplate(
                            "ExprBinaryOp - for non-records",
                            Misc.getLineColumnOf(node.ctx),
                            tmplExprBinaryOp,
                            "%'OPT-NEGATE'%",
                            "",
                            "%'OPERATION'%",
                            node.opStr,
                            "%'OP-EXTENSION'%",
                            node.opExtension,
                            "%'+LEFT-OPERAND'%",
                            visit(node.left),
                            "%'+RIGHT-OPERAND'%",
                            visit(node.right));
        } else {

            javaTypesUsed.add("java.util.Objects");

            boolean isEq = node.opStr.equals("Eq");

            tmpl =
                    new CodeTemplate(
                            "ExprBinaryOp - for records",
                            Misc.getLineColumnOf(node.ctx),
                            tmplExprBinaryOp,
                            "%'OPT-NEGATE'%",
                            (isEq ? "" : "!"),
                            "%'OPERATION'%",
                            "Eq",
                            "%'OP-EXTENSION'%",
                            node.recordTypeOfOperands.javaCode,
                            "%'+LEFT-OPERAND'%",
                            visit(node.left),
                            "%'+RIGHT-OPERAND'%",
                            visit(node.right));
        }

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprCase
    //

    private static String[] tmplExprCase =
            new String[] {
                "(new Object() { %'RESULT-TYPE'% invoke(%'SELECTOR-TYPE'% selector) // simple case expression",
                "   {",
                "  return",
                "    %'+WHEN-PARTS'%",
                "    %'+ELSE-PART'%;",
                "}}.invoke(",
                "  %'+SELECTOR-VALUE'%))"
            };

    @Override
    public CodeToResolve visitExprCase(ExprCase node) {

        assert node.selectorType != null;
        assert node.resultType != null;

        CodeTemplate tmpl;

        if (node.resultType == Type.NULL) {
            // in this case, every branch including else-part has null as its expression.
            tmpl = new CodeTemplate("ExprCase", Misc.UNKNOWN_LINE_COLUMN, "null");
        } else {
            tmpl =
                    new CodeTemplate(
                            "ExprCase",
                            Misc.UNKNOWN_LINE_COLUMN,
                            tmplExprCase,
                            "%'SELECTOR-TYPE'%",
                            getJavaCodeOfType(node.selectorType),
                            "%'+SELECTOR-VALUE'%",
                            visit(node.selector),
                            "%'+WHEN-PARTS'%",
                            visitNodeList(node.whenParts),
                            "%'+ELSE-PART'%",
                            node.elsePart == null ? "null" : visit(node.elsePart),
                            "%'RESULT-TYPE'%",
                            getJavaCodeOfType(node.resultType));
        }

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprCond
    //

    private static String[] tmplExprCond =
            new String[] {"(", "  %'+COND-PARTS'%", "  %'+ELSE-PART'%)"};

    @Override
    public CodeToResolve visitExprCond(ExprCond node) {

        assert node.resultType != null;

        CodeTemplate tmpl;

        if (node.resultType == Type.NULL) {
            // in this case, every branch including else has null as its expression.
            tmpl = new CodeTemplate("ExprCond", Misc.UNKNOWN_LINE_COLUMN, "null");
        } else {
            tmpl =
                    new CodeTemplate(
                            "ExprCond",
                            Misc.UNKNOWN_LINE_COLUMN,
                            tmplExprCond,
                            "%'+COND-PARTS'%",
                            visitNodeList(node.condParts),
                            "%'+ELSE-PART'%",
                            node.elsePart == null ? "null" : visit(node.elsePart));
        }

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprCursorAttr
    //

    private static final String tmplIsOpen =
            "((%'CURSOR'% == null) ? Boolean.FALSE : %'CURSOR'%.%'METHOD'%())";

    private static final String tmplOthers =
            "((%'CURSOR'% == null) ? (%'JAVA-TYPE'%) throwInvalidCursor(\"%'SUBMSG'%\") : %'CURSOR'%.%'METHOD'%())";

    @Override
    public CodeToResolve visitExprCursorAttr(ExprCursorAttr node) {

        CodeTemplate tmpl;

        if (node.attr == ExprCursorAttr.Attr.ISOPEN) {
            tmpl =
                    new CodeTemplate(
                            "ExprCursorAttr",
                            Misc.getLineColumnOf(node.ctx),
                            tmplIsOpen,
                            "%'CURSOR'%",
                            node.id.javaCode(),
                            "%'METHOD'%",
                            node.attr.method);
        } else {
            tmpl =
                    new CodeTemplate(
                            "ExprCursorAttr",
                            Misc.getLineColumnOf(node.ctx),
                            tmplOthers,
                            "%'CURSOR'%",
                            node.id.javaCode(),
                            "%'JAVA-TYPE'%",
                            getJavaCodeOfType(node.attr.ty),
                            "%'SUBMSG'%",
                            "tried to retrieve an attribute from an unopened SYS_REFCURSOR",
                            "%'METHOD'%",
                            node.attr.method);
        }

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprDate(ExprDate node) {

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprDate", Misc.UNKNOWN_LINE_COLUMN, node.javaCode(javaTypesUsed));
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprDatetime(ExprDatetime node) {

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprDatetime", Misc.UNKNOWN_LINE_COLUMN, node.javaCode(javaTypesUsed));
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprFalse(ExprFalse node) {

        CodeTemplate tmpl =
                new CodeTemplate("ExprFalse", Misc.UNKNOWN_LINE_COLUMN, node.javaCode());
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprField(ExprField node) {

        CodeTemplate tmpl =
                new CodeTemplate("ExprField", Misc.getLineColumnOf(node.ctx), node.javaCode());
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprGlobalFuncCall
    //

    private static String[] tmplExprGlobalFuncCall_notInLoop =
            new String[] {
                "(new Object() { // global function call: %'FUNC-NAME'%",
                "  %'RETURN-TYPE'% invoke(%'PARAMETERS'%) {",
                "    CallableStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "    try {",
                "      pstmt_%'SQL-SERIAL-NO'% = conn.prepareCall(\"%'DYNAMIC-SQL'%\");",
                "      pstmt_%'SQL-SERIAL-NO'%.registerOutParameter(1, java.sql.Types.OTHER);",
                "      %'+SET-GLOBAL-FUNC-ARGS'%",
                "      pstmt_%'SQL-SERIAL-NO'%.execute();",
                "      %'RETURN-TYPE'% ret = (%'RETURN-TYPE'%) pstmt_%'SQL-SERIAL-NO'%.getObject(1);",
                "      %'+UPDATE-GLOBAL-FUNC-OUT-ARGS'%",
                "      return ret;",
                "    } catch (SQLException e) {",
                "      Server.log(e);",
                "      throw new SQL_ERROR(e.getMessage());",
                "    } finally {",
                "      if (pstmt_%'SQL-SERIAL-NO'% != null) {",
                "        try {",
                "          pstmt_%'SQL-SERIAL-NO'%.close();",
                "        } catch (SQLException e) {",
                "          throw new SQL_ERROR(e.getMessage());",
                "        }",
                "      }",
                "    }",
                "  }",
                "}.invoke(",
                "  %'+ARGUMENTS'%",
                "))"
            };

    private static String[] tmplExprGlobalFuncCall_inLoop =
            new String[] {
                "(new Object() { // global function call: %'FUNC-NAME'%",
                "  %'RETURN-TYPE'% invoke(%'PARAMETERS'%) {",
                "    CallableStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "    try {",
                "      pstmt_%'SQL-SERIAL-NO'% = pstmtRef_%'SQL-SERIAL-NO'%[0];",
                "      if (pstmt_%'SQL-SERIAL-NO'% == null) {",
                // check if it is null to prepare the statement only once in the loop
                "        pstmt_%'SQL-SERIAL-NO'% = conn.prepareCall(\"%'DYNAMIC-SQL'%\");",
                "        pstmtRef_%'SQL-SERIAL-NO'%[0] = pstmt_%'SQL-SERIAL-NO'%;",
                "      }",
                "      pstmt_%'SQL-SERIAL-NO'%.registerOutParameter(1, java.sql.Types.OTHER);",
                "      %'+SET-GLOBAL-FUNC-ARGS'%",
                "      pstmt_%'SQL-SERIAL-NO'%.execute();",
                "      %'RETURN-TYPE'% ret = (%'RETURN-TYPE'%) pstmt_%'SQL-SERIAL-NO'%.getObject(1);",
                "      %'+UPDATE-GLOBAL-FUNC-OUT-ARGS'%",
                "      return ret;",
                "    } catch (SQLException e) {",
                "      Server.log(e);",
                "      throw new SQL_ERROR(e.getMessage());",
                // no Statement.close() call in a finally clause: it is done right after the
                // outermost loop
                "    }",
                "  }",
                "}.invoke(",
                "  %'+ARGUMENTS'%",
                "))"
            };

    // direct call to the generated Java class of a PL/CSQL routine/package member
    private static String[] tmplExprGlobalFuncCall_direct =
            new String[] {
                "(new Object() { // global function call (direct): %'FUNC-NAME'%",
                "  %'RETURN-TYPE'% invoke(%'PARAMETERS'%) {",
                "    %'+AUTH-CHECK'%",
                "    %'+ALLOC-COERCED-OUT-ARGS'%",
                // TODO: evaluate the direct access of the target class
                // "    %'RETURN-TYPE'% ret = %'TARGET-CLASS'%.%'METHOD-NAME'%(%'ARGS'%);",
                "    %'RETURN-TYPE'% ret;",
                "    if (%'DCC'%.method[%'METHOD-SLOT'%] == null) {",
                "      %'DCC'%.method[%'METHOD-SLOT'%] = reflectMethod(%'DCC'%.targetClass[%'TARGET-CLASS-SLOT'%], \"%'METHOD-NAME'%\", %'PARAM-CLASSES'%);",
                "    }",
                "    if (\"%'CURRENT-OWNER'%\".equals(%'DCC'%.ownerName[%'TARGET-CLASS-SLOT'%])) {",
                "      ret = (%'RETURN-TYPE'%) invokeMethod(%'DCC'%.method[%'METHOD-SLOT'%], %'ARGS'%);",
                "    } else {",
                "      pushExecRight(%'DCC'%.ownerName[%'TARGET-CLASS-SLOT'%]);",
                "      try {",
                "        ret = (%'RETURN-TYPE'%) invokeMethod(%'DCC'%.method[%'METHOD-SLOT'%], %'ARGS'%);",
                "      } finally {",
                "        popExecRight();",
                "      }",
                "    }",
                "    %'+UPDATE-OUT-ARGS'%",
                "    return ret;",
                "  }",
                "}.invoke(",
                "  %'+ARGUMENTS'%",
                "))"
            };

    // simple (unqualified) name = the last dot-separated segment
    private static String simpleName(String qualifiedName) {
        int dot = qualifiedName.lastIndexOf('.');
        return dot < 0 ? qualifiedName : qualifiedName.substring(dot + 1);
    }

    private String getParamClasses(int paramSize, NodeList<DeclParam> paramList) {

        assert paramSize > 0;

        StringBuilder sb = new StringBuilder();

        for (int i = 0; i < paramSize; i++) {

            if (i > 0) {
                sb.append(", ");
            }

            DeclParam p = paramList.nodes.get(i);

            if (p instanceof DeclParamOut) {
                sb.append(getJavaCodeOfType(p.typeSpec) + "[].class");
            } else {
                sb.append(getJavaCodeOfType(p.typeSpec) + ".class");
            }
        }

        return sb.toString();
    }

    @Override
    public CodeToResolve visitExprGlobalFuncCall(ExprGlobalFuncCall node) {

        assert node.decl != null;

        if (!Misc.isEmptyStr(node.targetClass) && !node.usesDefaultArg) {
            // PL/CSQL target call without using default arguments: call the method of its generated
            // Java class directly (same package, so the simple class name is enough)

            int paramSize = node.decl.paramList.nodes.size();
            String wrapperParam = getCallWrapperParam(paramSize, node.args, node.decl.paramList);
            LocalCallCodeSnippets code =
                    getLocalCallCodeSnippets(paramSize, node.args, node.decl.paramList);

            int targetClassSlot = getTargetClassSlot(node.targetClass);
            int methodSlot = getMethodSlot(node.targetClass, node.uniqueName);

            CodeTemplate tmpl =
                    new CodeTemplate(
                            "ExprGlobalFuncCall (direct)",
                            Misc.getLineColumnOf(node.ctx),
                            tmplExprGlobalFuncCall_direct,
                            "%'FUNC-NAME'%",
                            node.name,
                            "%'+AUTH-CHECK'%",
                            getAuthCheckCode(node.targetClass, node.uniqueName),
                            "%'DCC'%",
                            dccVar,
                            // TODO: evaluate the direct access of the target class, which is not
                            // used now because
                            // it does not cope with recompilation of the callee as is.
                            // "%'TARGET-CLASS'%",
                            // node.targetClass,
                            "%'METHOD-NAME'%",
                            simpleName(node.name),
                            "%'RETURN-TYPE'%",
                            getJavaCodeOfType(node.decl.retTypeSpec),
                            "%'CURRENT-OWNER'%",
                            unitOwner,
                            "%'TARGET-CLASS-SLOT'%",
                            Integer.toString(targetClassSlot),
                            "%'METHOD-SLOT'%",
                            Integer.toString(methodSlot),
                            "%'PARAMETERS'%",
                            wrapperParam,
                            "%'PARAM-CLASSES'%",
                            paramSize == 0
                                    ? "(Class<?>[]) null"
                                    : getParamClasses(paramSize, node.decl.paramList),
                            "%'+ALLOC-COERCED-OUT-ARGS'%",
                            code.allocCoercedOutArgs,
                            "%'ARGS'%",
                            paramSize == 0
                                    ? "(Object[]) null"
                                    : ("new Object[] {" + code.argsToLocal + "}"),
                            "%'+UPDATE-OUT-ARGS'%",
                            code.updateOutArgs,
                            "%'+ARGUMENTS'%",
                            visitArguments(node.args, node.decl.paramList, true));

            return applyCoercion(node.coercion, tmpl, node.ctx);
        }

        // Java SP target: call through a SQL CALL statement (unchanged)
        int argSize = node.args.nodes.size();
        String dynSql = String.format("?= call %s(%s)", node.name, getQuestionMarks(argSize));
        String wrapperParam = getCallWrapperParam(argSize, node.args, node.decl.paramList);
        GlobalCallCodeSnippets code =
                getGlobalCallCodeSnippets(argSize, 2, node.args, node.decl.paramList);

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprGlobalFuncCall",
                        Misc.getLineColumnOf(node.ctx),
                        node.reachableFromLoop
                                ? tmplExprGlobalFuncCall_inLoop
                                : tmplExprGlobalFuncCall_notInLoop,
                        "%'FUNC-NAME'%",
                        node.name,
                        "%'DYNAMIC-SQL'%",
                        dynSql,
                        "%'RETURN-TYPE'%",
                        getJavaCodeOfType(node.decl.retTypeSpec),
                        "%'PARAMETERS'%",
                        wrapperParam,
                        "%'+SET-GLOBAL-FUNC-ARGS'%",
                        code.setArgs,
                        "%'+UPDATE-GLOBAL-FUNC-OUT-ARGS'%",
                        code.updateOutArgs,
                        "%'SQL-SERIAL-NO'%",
                        Integer.toString(node.sqlSerialNo),
                        "%'+ARGUMENTS'%",
                        visitArguments(node.args, node.decl.paramList, false));

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprId
    //

    @Override
    public CodeToResolve visitExprId(ExprId node) {

        CodeTemplate tmpl = new CodeTemplate("ExprId", Misc.UNKNOWN_LINE_COLUMN, node.javaCode());
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprIn
    //

    private static String[] tmplExprIn =
            new String[] {"opIn%'OP-EXTENSION'%(", "  %'+TARGET'%,", "  %'+IN-ELEMENTS'%", ")"};

    @Override
    public CodeToResolve visitExprIn(ExprIn node) {

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprIn",
                        Misc.getLineColumnOf(node.ctx),
                        tmplExprIn,
                        "%'OP-EXTENSION'%",
                        node.opExtension,
                        "%'+TARGET'%",
                        visit(node.target),
                        "%'+IN-ELEMENTS'%",
                        visitNodeList(node.inElements).setDelimiter(","));

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprLike
    //

    private static String[] tmplExprLike =
            new String[] {"opLike(", "  %'+TARGET'%,", "  %'+PATTERN'%,", "  %'ESCAPE'%", ")"};

    @Override
    public CodeToResolve visitExprLike(ExprLike node) {

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprLike",
                        Misc.getLineColumnOf(node.ctx),
                        tmplExprLike,
                        "%'+TARGET'%",
                        visit(node.target),
                        "%'+PATTERN'%",
                        visit(node.pattern),
                        "%'ESCAPE'%",
                        node.escape == null ? "null" : node.escape.javaCode());

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprBuiltInFuncCall
    //

    private static String[] tmplExprBuiltinFuncCall =
            new String[] {
                "(%'RESULT-TYPE'%) invokeBuiltinFunc(conn, \"%'CALL-STR'%\", %'RESULT-TYPE-CODE'%, %'PSTMT-REF'%,",
                "  %'+ARGS'%",
                ")"
            };

    @Override
    public CodeToResolve visitExprBuiltinFuncCall(ExprBuiltinFuncCall node) {

        assert node.args != null;
        assert node.resultType != null;
        String ty = getJavaCodeOfType(node.resultType);

        CodeTemplate tmpl;

        int argsLen = node.args.nodes.size();
        String callStr = getNormalCallStr(node.name, argsLen);
        String pstmtRefStr =
                node.reachableFromLoop ? String.format("pstmtRef_%d", node.sqlSerialNo) : "null";

        if (argsLen == 0) {

            tmpl =
                    new CodeTemplate(
                            "ExprBuiltinFuncCall without arguments",
                            Misc.getLineColumnOf(node.ctx),
                            String.format(
                                    "(%s) invokeBuiltinFunc(conn, \"%s\", %d, %s)",
                                    ty, callStr, node.resultType.idx, pstmtRefStr));
        } else {

            tmpl =
                    new CodeTemplate(
                            "ExprBuiltinFuncCall with arguments",
                            Misc.getLineColumnOf(node.ctx),
                            tmplExprBuiltinFuncCall,
                            "%'RESULT-TYPE'%",
                            ty,
                            "%'PSTMT-REF'%",
                            pstmtRefStr,
                            "%'CALL-STR'%",
                            callStr,
                            "%'RESULT-TYPE-CODE'%",
                            Integer.toString(node.resultType.idx),
                            // assumption: built-in functions do not have OUT parameters
                            "%'+ARGS'%",
                            visitNodeList(node.args).setDelimiter(","));
        }

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    private static String getNormalCallStr(String funcName, int argsLen) {

        String hostVarStr;
        if (SymbolStack.noParenBuiltInFunc.indexOf(funcName) >= 0) {
            assert argsLen == 0;
            hostVarStr = "";
        } else {
            hostVarStr = getHostVarsStr(argsLen);
        }

        return funcName + hostVarStr;
    }

    private static String getHostVarsStr(int len) {
        if (len == 0) {
            return "()";
        } else {
            String[] arr = new String[len];
            Arrays.fill(arr, "?");
            return String.format("(%s)", String.join(", ", arr));
        }
    }

    // -------------------------------------------------------------------------
    //

    private CodeToResolve genCodeOfSyntaxedCall(
            String callStr, BuiltinFuncCall node, Expr... args) {

        assert node.resultType != null;
        String ty = getJavaCodeOfType(node.resultType);

        int argsLen = args.length;
        NodeList<Expr> argsList = new NodeList<>();
        for (Expr arg : args) {
            argsList.nodes.add(arg);
        }

        String pstmtRefStr =
                node.reachableFromLoop ? String.format("pstmtRef_%d", node.sqlSerialNo) : "null";

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprSyntaxedCall",
                        Misc.getLineColumnOf(node.ctx),
                        tmplExprBuiltinFuncCall,
                        "%'RESULT-TYPE'%",
                        ty,
                        "%'PSTMT-REF'%",
                        pstmtRefStr,
                        "%'CALL-STR'%",
                        callStr,
                        "%'RESULT-TYPE-CODE'%",
                        Integer.toString(node.resultType.idx),
                        // assumption: built-in functions do not have OUT parameters
                        "%'+ARGS'%",
                        visitNodeList(argsList).setDelimiter(","));

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprSyntaxedCallAdddate(ExprSyntaxedCallAdddate node) {
        String callStr = String.format("ADDDATE(?, INTERVAL ? %s)", node.timeUnit);
        return genCodeOfSyntaxedCall(callStr, node, node.date, node.delta);
    }

    // -------------------------------------------------------------------------
    //

    @Override
    public CodeToResolve visitExprSyntaxedCallCast(ExprSyntaxedCallCast node) {
        String callStr = String.format("CAST(? as %s)", node.tySpec.type.plcName);
        return genCodeOfSyntaxedCall(callStr, node, node.arg);
    }

    // -------------------------------------------------------------------------
    //

    @Override
    public CodeToResolve visitExprSyntaxedCallChr(ExprSyntaxedCallChr node) {
        String callStr = String.format("CHR(? USING %s)", node.isUtf8 ? "utf8" : "iso88591");
        return genCodeOfSyntaxedCall(callStr, node, node.arg);
    }

    // -------------------------------------------------------------------------
    //

    @Override
    public CodeToResolve visitExprSyntaxedCallExtract(ExprSyntaxedCallExtract node) {
        String callStr = String.format("EXTRACT(%s FROM ?)", node.timeField);
        return genCodeOfSyntaxedCall(callStr, node, node.arg);
    }

    // -------------------------------------------------------------------------
    //

    @Override
    public CodeToResolve visitExprSyntaxedCallPosition(ExprSyntaxedCallPosition node) {
        String callStr = "POSITION(? IN ?)";
        return genCodeOfSyntaxedCall(callStr, node, node.sub, node.whole);
    }

    // -------------------------------------------------------------------------
    //

    @Override
    public CodeToResolve visitExprSyntaxedCallSubdate(ExprSyntaxedCallSubdate node) {
        String callStr = String.format("SUBDATE(?, INTERVAL ? %s)", node.timeUnit);
        return genCodeOfSyntaxedCall(callStr, node, node.date, node.delta);
    }

    // -------------------------------------------------------------------------
    //

    @Override
    public CodeToResolve visitExprSyntaxedCallTrim(ExprSyntaxedCallTrim node) {
        String callStr =
                String.format("TRIM(%s %s FROM ?)", node.trimDir, node.trimStr == null ? "" : "?");
        if (node.trimStr == null) {
            return genCodeOfSyntaxedCall(callStr, node, node.str);
        } else {
            return genCodeOfSyntaxedCall(callStr, node, node.trimStr, node.str);
        }
    }

    // -------------------------------------------------------------------------
    // ExprLocalFuncCall
    //

    private static String[] tmplExprLocalFuncCall =
            new String[] {
                "(new Object() { // local function call: %'FUNC-NAME'%",
                "  %'RETURN-TYPE'% invoke(%'PARAMETERS'%) {",
                "    %'+ALLOC-COERCED-OUT-ARGS'%",
                "    %'RETURN-TYPE'% ret = %'CALLEE'%(%'ARGS'%);",
                "    %'+UPDATE-OUT-ARGS'%",
                "    return ret;",
                "  }",
                "}.invoke(",
                "  %'+ARGUMENTS'%",
                "))"
            };

    // A package spec item without its implementation is not called but implNotGiven(), which
    // throws IMPL_NOT_GIVEN, so that the exception gets the position of the call: the position
    // of a line in the routine itself would be that of the whole unit.
    private static boolean isImplNotGiven(DeclRoutine decl) {
        return decl.isPkgItem && decl.body == null && decl.bodyDecl == null;
    }

    private String getLocalCallee(DeclRoutine decl, boolean prefixDeclBlock) {
        if (isImplNotGiven(decl)) {
            return "implNotGiven";
        } else {
            return getLocalRoutinePrefix(decl, prefixDeclBlock) + decl.name;
        }
    }

    private String getLocalRoutinePrefix(DeclRoutine decl, boolean prefixDeclBlock) {
        if (decl.isPkgItem || decl.scope.level == SymbolStack.LEVEL_MAIN) {
            // a package item or the stored procedure/function being defined: a static member of
            // the unit class. Prefix the class name so that a routine of the same name in an inner
            // class does not hide it, as in a call qualified by the package or owner name.
            return unitClassName + ".";
        } else {
            return prefixDeclBlock ? decl.scope.block + "." : "";
        }
    }

    @Override
    public CodeToResolve visitExprLocalFuncCall(ExprLocalFuncCall node) {

        assert node.decl != null;

        int paramSize = node.decl.paramList.nodes.size();
        String wrapperParam = getCallWrapperParam(paramSize, node.args, node.decl.paramList);
        LocalCallCodeSnippets code =
                getLocalCallCodeSnippets(paramSize, node.args, node.decl.paramList);
        String callee = getLocalCallee(node.decl, node.prefixDeclBlock);

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprLocalFuncCall",
                        Misc.getLineColumnOf(node.ctx),
                        tmplExprLocalFuncCall,
                        "%'CALLEE'%",
                        callee,
                        "%'FUNC-NAME'%",
                        node.name,
                        "%'RETURN-TYPE'%",
                        getJavaCodeOfType(node.decl.retTypeSpec),
                        "%'PARAMETERS'%",
                        wrapperParam,
                        "%'+ALLOC-COERCED-OUT-ARGS'%",
                        code.allocCoercedOutArgs,
                        "%'ARGS'%",
                        getLocalCallArgs(node.decl, code.argsToLocal),
                        "%'+UPDATE-OUT-ARGS'%",
                        code.updateOutArgs,
                        "%'+ARGUMENTS'%",
                        visitArguments(node.args, node.decl.paramList, true));

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprNull
    //

    @Override
    public CodeToResolve visitExprNull(ExprNull node) {

        CodeTemplate tmpl = new CodeTemplate("ExprNull", Misc.UNKNOWN_LINE_COLUMN, "null");

        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprUint(ExprUint node) {
        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprUnit", Misc.UNKNOWN_LINE_COLUMN, node.javaCode(javaTypesUsed));
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprFloat(ExprFloat node) {
        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprFloat", Misc.UNKNOWN_LINE_COLUMN, node.javaCode(javaTypesUsed));
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprSerialVal
    //

    private static String[] tmplExprSerialVal_notInLoop =
            new String[] {
                "(new Object() {",
                "  BigDecimal getSerialVal() {",
                "    PreparedStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "    try {",
                "      BigDecimal ret;",
                "      pstmt_%'SQL-SERIAL-NO'% = conn.prepareStatement(\"select %'SERIAL-NAME'%.%'SERIAL-VAL'%\");",
                "      ResultSet r = pstmt_%'SQL-SERIAL-NO'%.executeQuery();",
                "      if (r.next()) {",
                "        ret = r.getBigDecimal(1);",
                "        if (ret != null && r.wasNull()) {",
                "          ret = null;",
                "        }",
                "      } else {",
                "        ret = null;",
                "      }",
                "      return ret;",
                "    } catch (SQLException e) {",
                "      Server.log(e);",
                "      throw new SQL_ERROR(\"serial value unavailable\");",
                "    } finally {",
                "      if (pstmt_%'SQL-SERIAL-NO'% != null) {",
                "        try {",
                "          pstmt_%'SQL-SERIAL-NO'%.close();",
                "        } catch (SQLException e) {",
                "          throw new SQL_ERROR(e.getMessage());",
                "        }",
                "      }",
                "    }",
                "  }",
                "}.getSerialVal())"
            };

    private static String[] tmplExprSerialVal_inLoop =
            new String[] {
                "(new Object() {",
                "  BigDecimal getSerialVal() {",
                "    PreparedStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "    try {",
                "      BigDecimal ret;",
                "      pstmt_%'SQL-SERIAL-NO'% = pstmtRef_%'SQL-SERIAL-NO'%[0];",
                "      if (pstmt_%'SQL-SERIAL-NO'% == null) {",
                // check if it is null to prepare the statement only once in the loop
                "        pstmt_%'SQL-SERIAL-NO'% = conn.prepareStatement(\"select %'SERIAL-NAME'%.%'SERIAL-VAL'%\");",
                "        pstmtRef_%'SQL-SERIAL-NO'%[0] = pstmt_%'SQL-SERIAL-NO'%;",
                "      }",
                "      ResultSet r = pstmt_%'SQL-SERIAL-NO'%.executeQuery();",
                "      if (r.next()) {",
                "        ret = r.getBigDecimal(1);",
                "        if (ret != null && r.wasNull()) {",
                "          ret = null;",
                "        }",
                "      } else {",
                "        ret = null;",
                "      }",
                "      return ret;",
                "    } catch (SQLException e) {",
                "      Server.log(e);",
                "      throw new SQL_ERROR(\"serial value unavailable\");",
                // no Statement.close() call in a finally clause: it is done right after the
                // outermost loop
                "    }",
                "  }",
                "}.getSerialVal())"
            };

    @Override
    public CodeToResolve visitExprSerialVal(ExprSerialVal node) {

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprSerialVal",
                        Misc.getLineColumnOf(node.ctx),
                        node.reachableFromLoop
                                ? tmplExprSerialVal_inLoop
                                : tmplExprSerialVal_notInLoop,
                        "%'SQL-SERIAL-NO'%",
                        Integer.toString(node.sqlSerialNo),
                        "%'SERIAL-NAME'%",
                        node.name,
                        "%'SERIAL-VAL'%",
                        (node.mode == ExprSerialVal.SerialVal.CURR_VAL)
                                ? "CURRENT_VALUE"
                                : "NEXT_VALUE");
        javaTypesUsed.add("java.math.BigDecimal");
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprSqlRowCount(ExprSqlRowCount node) {

        CodeTemplate tmpl =
                new CodeTemplate("ExprSqlRowCount", Misc.UNKNOWN_LINE_COLUMN, "sql_rowcount[0]");
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprStr(ExprStr node) {

        CodeTemplate tmpl = new CodeTemplate("ExprStr", Misc.UNKNOWN_LINE_COLUMN, node.javaCode());
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprTime(ExprTime node) {

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprTime", Misc.UNKNOWN_LINE_COLUMN, node.javaCode(javaTypesUsed));
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprTrue(ExprTrue node) {

        CodeTemplate tmpl = new CodeTemplate("ExprTrue", Misc.UNKNOWN_LINE_COLUMN, "true");
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // ExprUnaryOp
    //

    private static String[] tmplExprUnaryOp =
            new String[] {"op%'OPERATION'%(", "  %'+OPERAND'%", ")"};

    @Override
    public CodeToResolve visitExprUnaryOp(ExprUnaryOp node) {

        CodeTemplate tmpl;
        tmpl =
                new CodeTemplate(
                        "ExprUnaryOp",
                        Misc.getLineColumnOf(node.ctx),
                        tmplExprUnaryOp,
                        "%'OPERATION'%",
                        node.opStr,
                        "%'+OPERAND'%",
                        visit(node.operand));
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprTimestamp(ExprTimestamp node) {

        CodeTemplate tmpl =
                new CodeTemplate("ExprTimestamp", Misc.UNKNOWN_LINE_COLUMN, node.javaCode());
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprAutoParam(ExprAutoParam node) {

        CodeTemplate tmpl =
                new CodeTemplate(
                        "ExprAutoParam", Misc.UNKNOWN_LINE_COLUMN, node.javaCode(javaTypesUsed));
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprSqlCode(ExprSqlCode node) {

        CodeTemplate tmpl =
                new CodeTemplate("ExprSqlCode", Misc.UNKNOWN_LINE_COLUMN, node.javaCode());
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    @Override
    public CodeToResolve visitExprSqlErrm(ExprSqlErrm node) {

        CodeTemplate tmpl =
                new CodeTemplate("ExprSqlCode", Misc.UNKNOWN_LINE_COLUMN, node.javaCode());
        return applyCoercion(node.coercion, tmpl, node.ctx);
    }

    // -------------------------------------------------------------------------
    // StmtAssign
    //

    private static final String[] tmplAssignNullToRecord =
            new String[] {"(", "%'+DST-EXPR'%).setNull(", "  %'+SRC-EXPR'%);"};

    private static final String[] tmplAssignRecordToRecord =
            new String[] {
                "setFieldsOf%'SRC-RECORD'%_To_%'DST-RECORD'%(",
                "  %'+SRC-EXPR'%,",
                "  %'+DST-EXPR'%);"
            };

    private static final String[] tmplAssignNotNull =
            new String[] {
                "%'+TARGET'% = checkNotNull(", "  %'+VAL'%, \"NOT NULL constraint violated\");"
            };
    private static final String[] tmplAssignNullable =
            new String[] {"%'+TARGET'% =", "  %'+VAL'%;"};

    @Override
    public CodeToResolve visitStmtAssign(StmtAssign node) {

        if (node.val.coercion instanceof Coercion.NullToRecord) {

            node.val.coercion = null; // small optimization: suppressing null record creation

            return new CodeTemplate(
                    "StmtAssign - null to record",
                    Misc.getLineColumnOf(node.ctx),
                    tmplAssignNullToRecord,
                    "%'+SRC-EXPR'%",
                    visit(node.val),
                    "%'+DST-EXPR'%",
                    visit(node.target));

        } else if (node.val.coercion instanceof Coercion.RecordToRecord) {

            Coercion c = node.val.coercion;
            node.val.coercion = null; // small optimization: suppressing null record creation

            return new CodeTemplate(
                    "StmtAssign - record to record",
                    Misc.getLineColumnOf(node.ctx),
                    tmplAssignRecordToRecord,
                    "%'SRC-RECORD'%",
                    c.src.javaCode,
                    "%'DST-RECORD'%",
                    c.dst.javaCode,
                    "%'+SRC-EXPR'%",
                    visit(node.val),
                    "%'+DST-EXPR'%",
                    visit(node.target));
        }

        boolean checkNotNull = false;
        if (node.target instanceof ExprId) {
            ExprId targetId = (ExprId) node.target;
            if (targetId.decl instanceof DeclVar && ((DeclVar) targetId.decl).notNull) {
                checkNotNull = true;
            }
        }
        if (checkNotNull) {

            return new CodeTemplate(
                    "StmtAssign - not null",
                    Misc.getLineColumnOf(node.ctx),
                    tmplAssignNotNull,
                    "%'+TARGET'%",
                    visit(node.target),
                    "%'+VAL'%",
                    visit(node.val));
        } else {

            return new CodeTemplate(
                    "StmtAssign - nullable",
                    Misc.UNKNOWN_LINE_COLUMN,
                    tmplAssignNullable,
                    "%'+TARGET'%",
                    visit(node.target),
                    "%'+VAL'%",
                    visit(node.val));
        }
    }

    // -------------------------------------------------------------------------
    // StmtBasicLoop
    //

    // NOTE: why I use 'while(opNot(false))' instead of simpler 'while(true)':
    // Compiling Java code below with javac causes 'unreachable statement' error
    //     while (true) {
    //         ... // no break
    //     }
    //     ... // a statement
    // However, compiling the following does not
    //     while (opNot(false)) {
    //         ... // no break
    //     }
    //     ... // a statement
    // It seems that static analysis of javac does not go beyond method call boundaries

    private static String[] tmplStmtBasicLoop =
            new String[] {"%'OPT-LABEL'%", "while (opNot(false)) {", "  %'+STATEMENTS'%", "}"};

    @Override
    public CodeToResolve visitStmtBasicLoop(StmtBasicLoop node) {

        CodeTemplate ret =
                new CodeTemplate(
                        "StmtBasicLoop",
                        Misc.UNKNOWN_LINE_COLUMN,
                        tmplStmtBasicLoop,
                        "%'OPT-LABEL'%",
                        node.declLabel == null ? "" : node.declLabel.javaCode(),
                        "%'+STATEMENTS'%",
                        visitNodeList(node.stmts));
        return ret;
    }

    // -------------------------------------------------------------------------
    // StmtBlock
    //

    private static String[] tmplStmtBlock =
            new String[] {"{", "  %'+DECL-CLASS'%", "", "  %'+BODY'%", "}"};

    @Override
    public CodeToResolve visitStmtBlock(StmtBlock node) {

        Object declClass =
                node.decls == null
                        ? ""
                        : new CodeTemplate(
                                "DeclClass of Block",
                                Misc.UNKNOWN_LINE_COLUMN,
                                tmplDeclBlock,
                                "%'BLOCK'%",
                                node.block,
                                "%'+DECLARATIONS'%",
                                visitNodeList(node.decls));

        return new CodeTemplate(
                "StmtBlock",
                Misc.UNKNOWN_LINE_COLUMN,
                tmplStmtBlock,
                "%'+DECL-CLASS'%",
                declClass,
                "%'+BODY'%",
                visit(node.body));
    }

    @Override
    public CodeToResolve visitStmtExit(StmtExit node) {
        return new CodeTemplate("StmtExit", Misc.UNKNOWN_LINE_COLUMN, node.javaCode());
    }

    // -------------------------------------------------------------------------
    // StmtCase
    //
    private static String[] tmplStmtCase =
            new String[] {
                "{",
                "  %'SELECTOR-TYPE'% selector_%'LEVEL'% =",
                "    %'+SELECTOR-VALUE'%;",
                "  %'+WHEN-PARTS'% else {",
                "    %'+ELSE-PART'%",
                "  }",
                "}"
            };

    @Override
    public CodeToResolve visitStmtCase(StmtCase node) {

        assert node.selectorType != null;

        return new CodeTemplate(
                "StmtCase",
                Misc.getLineColumnOf(node.ctx),
                tmplStmtCase,
                "%'SELECTOR-TYPE'%",
                getJavaCodeOfType(node.selectorType),
                "%'+SELECTOR-VALUE'%",
                visit(node.selector),
                "%'+WHEN-PARTS'%",
                visitNodeList(node.whenParts).setDelimiter(" else"),
                "%'+ELSE-PART'%",
                node.elsePart == null ? "throw new CASE_NOT_FOUND();" : visit(node.elsePart),
                "%'LEVEL'%",
                Integer.toString(node.level) // level replacement must go last
                );
    }

    // -------------------------------------------------------------------------
    // StmtCommit
    //

    private static String[] tmplStmtCommit =
            new String[] {
                "try {",
                "  conn.commit();",
                "  sql_rowcount[0] = 0L;",
                "} catch (SQLException e) {",
                "  Server.log(e);",
                "  throw new SQL_ERROR(e.getMessage());",
                "}"
            };

    @Override
    public CodeToResolve visitStmtCommit(StmtCommit node) {
        return new CodeTemplate("StmtCommit", Misc.getLineColumnOf(node.ctx), tmplStmtCommit);
    }

    @Override
    public CodeToResolve visitStmtContinue(StmtContinue node) {
        return new CodeTemplate("StmtContinue", Misc.UNKNOWN_LINE_COLUMN, node.javaCode());
    }

    // -------------------------------------------------------------------------
    // CursorClose
    //

    private static String[] tmplStmtCursorClose =
            new String[] {
                "// cursor close",
                "if (%'CURSOR'% != null && %'CURSOR'%.isOpen()) {",
                "  %'CURSOR'%.close();",
                "} else {",
                "  throw new INVALID_CURSOR(\"tried to close an unopened cursor\");",
                "}"
            };

    @Override
    public CodeToResolve visitStmtCursorClose(StmtCursorClose node) {

        return new CodeTemplate(
                "StmtCursorClose",
                Misc.getLineColumnOf(node.ctx),
                tmplStmtCursorClose,
                "%'CURSOR'%",
                node.id.javaCode());
    }

    // -------------------------------------------------------------------------
    // StmtCursorFetch
    //

    private static String[] tmplStmtCursorFetch =
            new String[] {
                "try { // cursor fetch",
                "  if (%'CURSOR'% == null) {",
                "    throw new INVALID_CURSOR(\"the cursor is NULL\");",
                "  }",
                "  %'+OPT-CHECK-SELECT-LIST-LENGTH'%",
                "  ResultSet rs = %'CURSOR'%.rs;",
                "  if (%'CURSOR'%.fetch()) {",
                "    %'+SET-INTO-VARIABLES'%",
                "  }",
                "} catch (SQLException e) {",
                "  Server.log(e);",
                "  if (e.getErrorCode() == CUBRIDServerSideJDBCErrorCode.ER_SP_INVALID_CURSOR) {",
                "    throw new INVALID_CURSOR(e.getMessage());",
                "  } else {",
                "    throw new SQL_ERROR(e.getMessage());",
                "  }",
                "}"
            };

    private String[] getSetIntoTargetsCode(StmtCursorFetch node) {

        List<String> ret = new LinkedList<>();

        assert node.coercions != null;
        assert node.coercions.size() == node.intoTargetList.size();

        int i = 0;
        for (Expr target : node.intoTargetList) {

            assert target instanceof AssignTarget;

            String resultStr;
            if (node.columnTypeList == null) {
                // cursor is a SYS_REFCURSOR
                resultStr = String.format("rs.getObject(%d)", i + 1);
            } else {
                resultStr =
                        String.format(
                                "(%s) rs.getObject(%d)",
                                getJavaCodeOfType(node.columnTypeList.get(i)), i + 1);
            }

            Coercion c = node.coercions.get(i);
            String idCode = ((AssignTarget) target).javaCode();
            ret.add(String.format("%s = %s;", idCode, c.javaCode(resultStr)));
            ret.add(String.format("if (%1$s != null && rs.wasNull()) { %1$s = null; }", idCode));

            i++;
        }

        return ret.toArray(DUMMY_STRING_ARRAY);
    }

    @Override
    public CodeToResolve visitStmtCursorFetch(StmtCursorFetch node) {

        Object optCheckSelectListLength =
                node.columnTypeList != null
                        ? ""
                        : new CodeTemplate(
                                "Select list length check in StmtCursorFetch",
                                Misc.UNKNOWN_LINE_COLUMN,
                                "%'CURSOR'%.checkSelectListLength(%'INTO-VAR-COUNT'%);",
                                "%'INTO-VAR-COUNT'%",
                                Integer.toString(node.intoTargetList.size()));

        String[] setIntoTargets = getSetIntoTargetsCode(node);

        return new CodeTemplate(
                "StmtCursorFetch",
                Misc.getLineColumnOf(node.ctx),
                tmplStmtCursorFetch,
                "%'+OPT-CHECK-SELECT-LIST-LENGTH'%",
                optCheckSelectListLength,
                "%'CURSOR'%",
                node.id.javaCode(),
                "%'+SET-INTO-VARIABLES'%",
                setIntoTargets);
    }

    // -------------------------------------------------------------------------
    // StmtCursorOpen
    //

    private static String[] tmplStmtCursorOpenWithoutHostExprs =
            new String[] {"{ // cursor open", "  %'CURSOR'%.open(conn, null);", "}"};

    private static String[] tmplStmtCursorOpenWithHostExprs =
            new String[] {
                "{ // cursor open",
                "  %'+DUPLICATE-CURSOR-ARG'%",
                "  %'CURSOR'%.open(conn, null, new Object[] {",
                "    %'+HOST-EXPRS'%});",
                "}"
            };

    @Override
    public CodeToResolve visitStmtCursorOpen(StmtCursorOpen node) {

        DeclCursor decl = (DeclCursor) node.cursor.decl;
        if (decl.paramNumOfHostExpr.length == 0) {

            return new CodeTemplate(
                    "StmtCursorOpen",
                    Misc.getLineColumnOf(node.ctx),
                    tmplStmtCursorOpenWithoutHostExprs,
                    "%'CURSOR'%",
                    node.cursor.javaCode());
        } else {

            Object dupCursorArgs = getDupCursorArgs(node.args, decl.paramRefCounts);
            CodeTemplateList hostExprs =
                    getHostExprs(
                            node.cursor, node.args, decl.paramNumOfHostExpr, decl.paramRefCounts);

            return new CodeTemplate(
                    "StmtCursorOpen",
                    Misc.getLineColumnOf(node.ctx),
                    tmplStmtCursorOpenWithHostExprs,
                    "%'+DUPLICATE-CURSOR-ARG'%",
                    dupCursorArgs,
                    "%'CURSOR'%",
                    node.cursor.javaCode(),
                    "%'+HOST-EXPRS'%",
                    hostExprs,
                    "%'LEVEL'%",
                    Integer.toString(node.cursor.scope.level));
        }
    }

    // -------------------------------------------------------------------------
    // visitStmtSql (visitStmtExecImme, visitStmtStaticSql)
    //

    private static String[] tmplStmtSql_notInLoop =
            new String[] {
                "{ // %'KIND'% SQL statement",
                "  PreparedStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "  try {",
                "    String dynSql_%'LEVEL'% = checkNotNull(",
                "      %'+SQL'%, \"SQL part was evaluated to NULL\");",
                "    pstmt_%'SQL-SERIAL-NO'% = %'PREPARE'%;",
                "    %'+BAN-INTO-CLAUSE'%",
                "    %'+SET-USED-EXPR'%",
                "    if (pstmt_%'SQL-SERIAL-NO'%.execute()) {",
                // not from the Oracle specification, but from Oracle 19.0.0.0 behavior
                "      sql_rowcount[0] = 0L;",
                "      %'+HANDLE-INTO-CLAUSE'%",
                "    } else {",
                "      sql_rowcount[0] = (long) pstmt_%'SQL-SERIAL-NO'%.getUpdateCount();",
                "    }",
                "  } catch (SQLException e) {",
                "    Server.log(e);",
                "    throw new SQL_ERROR(e.getMessage());",
                "  } finally {",
                "    if (pstmt_%'SQL-SERIAL-NO'% != null) {",
                "      try {",
                "        pstmt_%'SQL-SERIAL-NO'%.close();",
                "      } catch (SQLException e) {",
                "        throw new SQL_ERROR(e.getMessage());",
                "      }",
                "    }",
                "  }",
                "}"
            };

    private static String[] tmplStmtSql_inLoop_notUsingRef =
            new String[] {
                "{ // %'KIND'% SQL statement",
                "  try {",
                // no Statement declaration: it is done right before the outermost loop
                "    String dynSql_%'LEVEL'% = checkNotNull(",
                "      %'+SQL'%, \"SQL part was evaluated to NULL\");",
                "    if (pstmt_%'SQL-SERIAL-NO'% == null) {",
                // check if it is null to prepare the statement only once in the loop
                "      pstmt_%'SQL-SERIAL-NO'% = %'PREPARE'%;",
                "    }",
                "    %'+BAN-INTO-CLAUSE'%",
                "    %'+SET-USED-EXPR'%",
                "    if (pstmt_%'SQL-SERIAL-NO'%.execute()) {",
                // not from the Oracle specification, but from Oracle 19.0.0.0 behavior
                "      sql_rowcount[0] = 0L;",
                "      %'+HANDLE-INTO-CLAUSE'%",
                "    } else {",
                "      sql_rowcount[0] = (long) pstmt_%'SQL-SERIAL-NO'%.getUpdateCount();",
                "    }",
                "  } catch (SQLException e) {",
                "    Server.log(e);",
                "    throw new SQL_ERROR(e.getMessage());",
                // no Statement.close() call in a finally clause: it is done right after the
                // outermost loop
                "  }",
                "}"
            };

    private static String[] tmplStmtSql_inLoop_usingRef =
            new String[] {
                "{ // %'KIND'% SQL statement",
                "  PreparedStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "  try {",
                "    String dynSql_%'LEVEL'% = checkNotNull(",
                "      %'+SQL'%, \"SQL part was evaluated to NULL\");",
                "    pstmt_%'SQL-SERIAL-NO'% = pstmtRef_%'SQL-SERIAL-NO'%[0];",
                "    if (pstmt_%'SQL-SERIAL-NO'% == null) {",
                // check if it is null to prepare the statement only once in the loop
                "      pstmt_%'SQL-SERIAL-NO'% = %'PREPARE'%;",
                "      pstmtRef_%'SQL-SERIAL-NO'%[0] = pstmt_%'SQL-SERIAL-NO'%;",
                "    }",
                "    %'+BAN-INTO-CLAUSE'%",
                "    %'+SET-USED-EXPR'%",
                "    if (pstmt_%'SQL-SERIAL-NO'%.execute()) {",
                // not from the Oracle specification, but from Oracle 19.0.0.0 behavior
                "      sql_rowcount[0] = 0L;",
                "      %'+HANDLE-INTO-CLAUSE'%",
                "    } else {",
                "      sql_rowcount[0] = (long) pstmt_%'SQL-SERIAL-NO'%.getUpdateCount();",
                "    }",
                "  } catch (SQLException e) {",
                "    Server.log(e);",
                "    throw new SQL_ERROR(e.getMessage());",
                // no Statement.close() call in a finally clause: it is done right after the
                // outermost loop
                "  }",
                "}"
            };

    private static String[] tmplHandleIntoClause =
            new String[] {
                "ResultSet r%'LEVEL'% = pstmt_%'SQL-SERIAL-NO'%.getResultSet();",
                "if (r%'LEVEL'% == null) {",
                // EXECUTE IMMEDIATE 'CALL ...' INTO ... leads to this line
                "  throw new SQL_ERROR(\"no result set\");",
                "}",
                "int i%'LEVEL'% = 0;",
                "while (r%'LEVEL'%.next()) {",
                "  i%'LEVEL'%++;",
                "  if (i%'LEVEL'% > 1) {",
                "    break;",
                "  } else {",
                "    %'+SET-RESULTS'%",
                "  }",
                "}",
                "if (i%'LEVEL'% == 0) {",
                "  throw new NO_DATA_FOUND();",
                "} else if (i%'LEVEL'% == 1) {",
                "  sql_rowcount[0] = 1L;",
                "} else {",
                "  sql_rowcount[0] = 1L;", // Surprise? Refer to the Spec.
                "  throw new TOO_MANY_ROWS();",
                "}"
            };

    private static String[] tmplBanIntoClause =
            new String[] {
                "ResultSetMetaData rsmd_%'LEVEL'% = pstmt_%'SQL-SERIAL-NO'%.getMetaData();",
                "if (rsmd_%'LEVEL'% == null || rsmd_%'LEVEL'%.getColumnCount() < 1) {",
                "  throw new SQL_ERROR(\"INTO clause must be used with a SELECT statement\");",
                "}"
            };

    private String[] getSetResultsCode(StmtSql node, List<Expr> intoTargetList) {

        List<String> ret = new LinkedList<>();

        int size = intoTargetList.size();
        assert node.coercions.size() == size;
        assert node.dynamic || (node.columnTypeList != null && node.columnTypeList.size() == size);

        int i = 0;
        for (Expr target : node.intoTargetList) {

            assert target instanceof AssignTarget;

            String resultStr;
            if (node.dynamic) {
                resultStr = String.format("r%%'LEVEL'%%.getObject(%d)", i + 1);
            } else {
                resultStr =
                        String.format(
                                "(%s) r%%'LEVEL'%%.getObject(%d)",
                                getJavaCodeOfType(node.columnTypeList.get(i)), i + 1);
            }

            Coercion c = node.coercions.get(i);
            String targetCode = ((AssignTarget) target).javaCode();
            ret.add(String.format("%s = %s;", targetCode, c.javaCode(resultStr)));
            ret.add(
                    String.format(
                            "if (%1$s != null && r%%'LEVEL'%%.wasNull()) { %1$s = null; }",
                            targetCode));

            if (target instanceof ExprId) {

                ExprId id = (ExprId) target;

                assert id.decl instanceof DeclVar || id.decl instanceof DeclParamOut
                        : "only variables or out-parameters can be used in into-clauses";

                if ((id.decl instanceof DeclVar) && ((DeclVar) id.decl).notNull) {
                    ret.add(
                            String.format(
                                    "checkNotNull(%s, \"NOT NULL constraint violated\");",
                                    targetCode));
                }
            }

            i++;
        }

        return ret.toArray(DUMMY_STRING_ARRAY);
    }

    private CodeToResolve visitStmtSql(StmtSql node) {

        Object setUsedExpr = getSetUsedExpr(node.usedExprList);

        Object handleIntoClause, banIntoClause;
        if (node.intoTargetList == null) {
            assert node.coercions == null;
            handleIntoClause = banIntoClause = "";
        } else {
            assert node.coercions != null;
            String[] setResults = getSetResultsCode(node, node.intoTargetList);
            handleIntoClause =
                    new CodeTemplate(
                            "into clause in SQL",
                            Misc.UNKNOWN_LINE_COLUMN,
                            tmplHandleIntoClause,
                            "%'+SET-RESULTS'%",
                            setResults);
            banIntoClause = tmplBanIntoClause;
        }

        String[] template =
                !node.reachableFromLoop
                        ? tmplStmtSql_notInLoop
                        : node.usingRef()
                                ? tmplStmtSql_inLoop_usingRef
                                : tmplStmtSql_inLoop_notUsingRef;
        // EXECUTE IMMEDIATE binds the USING values as IN only.
        // sqlVar must match the dynSql_%'LEVEL'% variable declared in the templates.
        String sqlVar = "dynSql_" + node.level;
        String prepare =
                node.dynamic
                        ? "prepareDynamicSql(conn, " + sqlVar + ")"
                        : "conn.prepareStatement(" + sqlVar + ")";

        return new CodeTemplate(
                "StmtSql",
                Misc.getLineColumnOf(node.ctx),
                template,
                "%'KIND'%",
                node.dynamic ? "dynamic" : "static",
                "%'PREPARE'%",
                prepare,
                "%'SQL-SERIAL-NO'%",
                Integer.toString(node.sqlSerialNo),
                "%'+SQL'%",
                visit(node.sql),
                "%'+BAN-INTO-CLAUSE'%",
                banIntoClause,
                "%'+SET-USED-EXPR'%",
                setUsedExpr,
                "%'+HANDLE-INTO-CLAUSE'%",
                handleIntoClause,
                "%'LEVEL'%",
                Integer.toString(node.level));
    }

    @Override
    public CodeToResolve visitStmtExecImme(StmtExecImme node) {
        return visitStmtSql(node);
    }

    @Override
    public CodeToResolve visitStmtStaticSql(StmtStaticSql node) {
        return visitStmtSql(node);
    }

    // -------------------------------------------------------------------------
    // StmtForCursorLoop
    //

    private static String[] tmplStmtForCursorLoopWithoutHostExprs =
            new String[] {
                "try { // for loop with a cursor",
                "  %'RECORD-CLASS'%[] %'RECORD'% = new %'RECORD-CLASS'%[] { new %'RECORD-CLASS'%() };",
                "  %'CURSOR'%.open(conn, %'PSTMT-REF'%);",
                "  ResultSet %'RECORD'%_r%'LEVEL'% = %'CURSOR'%.rs;",
                "  %'LABEL'%",
                "  while (%'CURSOR'%.fetch()) {",
                "    %'RECORD'%[0].set(",
                "      %'+RECORD-FIELD-VALUES'%",
                "    );",
                "    %'+STATEMENTS'%",
                "  }",
                "  %'CURSOR'%.close();",
                "} catch (SQLException e) {",
                "  Server.log(e);",
                "  throw new SQL_ERROR(e.getMessage());",
                "}"
            };

    private static String[] tmplStmtForCursorLoopWithHostExprs =
            new String[] {
                "try { // for loop with a cursor",
                "  %'RECORD-CLASS'%[] %'RECORD'% = new %'RECORD-CLASS'%[] { new %'RECORD-CLASS'%() };",
                "  %'+DUPLICATE-CURSOR-ARG'%",
                "  %'CURSOR'%.open(conn, %'PSTMT-REF'%,",
                "    %'+HOST-EXPRS'%);",
                "  ResultSet %'RECORD'%_r%'LEVEL'% = %'CURSOR'%.rs;",
                "  %'LABEL'%",
                "  while (%'CURSOR'%.fetch()) {",
                "    %'RECORD'%[0].set(",
                "      %'+RECORD-FIELD-VALUES'%",
                "    );",
                "    %'+STATEMENTS'%",
                "  }",
                "  %'CURSOR'%.close();",
                "} catch (SQLException e) {",
                "  Server.log(e);",
                "  throw new SQL_ERROR(e.getMessage());",
                "}"
            };

    private String[] getRecordSetArgs(String record, TypeRecord recTy, int level) {

        int i = 1;

        List<String> ret = new LinkedList<>();
        for (Misc.Pair<String, Type> field : recTy.selectList) {
            ret.add(
                    String.format(
                            "%s(%s) getFieldWithIndex(%s_r%d, %d)",
                            (i > 1 ? ", " : ""), getJavaCodeOfType(field.e2), record, level, i));
            i++;
        }

        return ret.toArray(DUMMY_STRING_ARRAY);
    }

    @Override
    public CodeToResolve visitStmtForCursorLoop(StmtForCursorLoop node) {

        String[] recordSetArgs =
                getRecordSetArgs(node.record, node.recordType, node.cursor.scope.level);

        DeclCursor decl = (DeclCursor) node.cursor.decl;

        String pstmtRefStr =
                node.reachableFromLoop ? String.format("pstmtRef_%d", node.sqlSerialNo) : "null";

        CodeTemplate ret;
        if (decl.paramNumOfHostExpr.length == 0) {

            ret =
                    new CodeTemplate(
                            "StmtForCursorLoop",
                            Misc.getLineColumnOf(node.ctx),
                            tmplStmtForCursorLoopWithoutHostExprs,
                            "%'RECORD-CLASS'%",
                            node.recordType.javaCode,
                            "%'+RECORD-FIELD-VALUES'%",
                            recordSetArgs,
                            "%'CURSOR'%",
                            node.cursor.javaCode(),
                            "%'PSTMT-REF'%",
                            pstmtRefStr,
                            "%'RECORD'%",
                            node.record,
                            "%'LABEL'%",
                            node.label == null ? "" : node.label + "_%'LEVEL'%:",
                            "%'LEVEL'%",
                            Integer.toString(node.cursor.scope.level),
                            "%'+STATEMENTS'%",
                            visitNodeList(node.stmts));
        } else {

            Object dupCursorArgs = getDupCursorArgs(node.cursorArgs, decl.paramRefCounts);
            CodeTemplateList hostExprs =
                    getHostExprs(
                            node.cursor,
                            node.cursorArgs,
                            decl.paramNumOfHostExpr,
                            decl.paramRefCounts);

            ret =
                    new CodeTemplate(
                            "StmtForCursorLoop",
                            Misc.getLineColumnOf(node.ctx),
                            tmplStmtForCursorLoopWithHostExprs,
                            "%'RECORD-CLASS'%",
                            node.recordType.javaCode,
                            "%'+RECORD-FIELD-VALUES'%",
                            recordSetArgs,
                            "%'+DUPLICATE-CURSOR-ARG'%",
                            dupCursorArgs,
                            "%'CURSOR'%",
                            node.cursor.javaCode(),
                            "%'PSTMT-REF'%",
                            pstmtRefStr,
                            "%'+HOST-EXPRS'%",
                            hostExprs,
                            "%'RECORD'%",
                            node.record,
                            "%'LABEL'%",
                            node.label == null ? "" : node.label + "_%'LEVEL'%:",
                            "%'LEVEL'%",
                            Integer.toString(node.cursor.scope.level),
                            "%'+STATEMENTS'%",
                            visitNodeList(node.stmts));
        }

        return ret;
    }

    // -------------------------------------------------------------------------
    // StmtForIterLoop
    //

    private static String[] tmplStmtForIterLoop =
            new String[] {
                "{ // for loop with integer iterator",
                "  int l%'LVL'% =",
                "    %'+LOWER-BOUND'%;",
                "  int u%'LVL'% =",
                "    %'+UPPER-BOUND'%;",
                "  int s%'LVL'% = checkForLoopIterStep(",
                "    %'+STEP'%);",
                "  int[] %'I'%_i%'LVL'% = new int[1];",
                "  %'OPT-LABEL'%",
                "  for (%'I'%_i%'LVL'%[0] = l%'LVL'%; %'I'%_i%'LVL'%[0] <= u%'LVL'%; %'I'%_i%'LVL'%[0] += s%'LVL'%) {",
                "    %'+STATEMENTS'%",
                "  }",
                "}"
            };

    private static String[] tmplStmtForIterLoopReverse =
            new String[] {
                "{ // for loop with integer iterator (reverse)",
                "  int l%'LVL'% =",
                "    %'+LOWER-BOUND'%;",
                "  int u%'LVL'% =",
                "    %'+UPPER-BOUND'%;",
                "  int s%'LVL'% = checkForLoopIterStep(",
                "    %'+STEP'%);",
                "  int[] %'I'%_i%'LVL'% = new int[1];",
                "  %'OPT-LABEL'%",
                "  for (%'I'%_i%'LVL'%[0] = u%'LVL'%; %'I'%_i%'LVL'%[0] >= l%'LVL'%; %'I'%_i%'LVL'%[0] -= s%'LVL'%) {",
                "    %'+STATEMENTS'%",
                "  }",
                "}"
            };

    @Override
    public CodeToResolve visitStmtForIterLoop(StmtForIterLoop node) {

        String labelStr = node.declLabel == null ? "" : node.declLabel.javaCode();

        CodeTemplate ret =
                new CodeTemplate(
                        "StmtForIterLoop",
                        Misc.getLineColumnOf(node.ctx),
                        node.reverse ? tmplStmtForIterLoopReverse : tmplStmtForIterLoop,
                        "%'LVL'%",
                        Integer.toString(node.iter.scope.level),
                        "%'OPT-LABEL'%",
                        labelStr,
                        "%'I'%",
                        node.iter.name,
                        "%'+LOWER-BOUND'%",
                        visit(node.lowerBound),
                        "%'+UPPER-BOUND'%",
                        visit(node.upperBound),
                        "%'+STEP'%",
                        node.step == null ? "1" : visit(node.step),
                        "%'+STATEMENTS'%",
                        visitNodeList(node.stmts));
        return ret;
    }

    // -------------------------------------------------------------------------
    // StmtForStaticSqlLoop
    //

    private static String[] tmplStmtForStaticSqlLoop_notInLoop =
            new String[] {
                "{ // for loop with static SQL",
                "  PreparedStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "  try {",
                "    %'RECORD-CLASS'%[] %'RECORD'% = new %'RECORD-CLASS'%[] { new %'RECORD-CLASS'%() };",
                "    String sql_%'LEVEL'% =",
                "      %'+SQL'%;",
                "    pstmt_%'SQL-SERIAL-NO'% = conn.prepareStatement(sql_%'LEVEL'%);",
                "    %'+SET-USED-EXPR'%",
                "    ResultSet %'RECORD'%_r%'LEVEL'% = pstmt_%'SQL-SERIAL-NO'%.executeQuery();", // never
                // null
                "    %'LABEL'%",
                "    while (%'RECORD'%_r%'LEVEL'%.next()) {",
                "      %'RECORD'%[0].set(",
                "        %'+RECORD-FIELD-VALUES'%",
                "      );",
                "      %'+STATEMENTS'%",
                "    }",
                "  } catch (SQLException e) {",
                "    Server.log(e);",
                "    throw new SQL_ERROR(e.getMessage());",
                "  } finally {",
                "    if (pstmt_%'SQL-SERIAL-NO'% != null) {",
                "      try {",
                "        pstmt_%'SQL-SERIAL-NO'%.close();",
                "      } catch (SQLException e) {",
                "        throw new SQL_ERROR(e.getMessage());",
                "      }",
                "    }",
                "  }",
                "}"
            };

    private static String[] tmplStmtForStaticSqlLoop_inLoop_notUsingRef =
            new String[] {
                "{ // for loop with static SQL",
                // no Statement declaration: it is done right before the outermost loop
                "  try {",
                "    %'RECORD-CLASS'%[] %'RECORD'% = new %'RECORD-CLASS'%[] { new %'RECORD-CLASS'%() };",
                "    if (pstmt_%'SQL-SERIAL-NO'% == null) {",
                // check if it is null to prepare the statement only once in the loop
                "      String sql_%'LEVEL'% =",
                "        %'+SQL'%;",
                "      pstmt_%'SQL-SERIAL-NO'% = conn.prepareStatement(sql_%'LEVEL'%);",
                "    }",
                "    %'+SET-USED-EXPR'%",
                "    ResultSet %'RECORD'%_r%'LEVEL'% = pstmt_%'SQL-SERIAL-NO'%.executeQuery();",
                "    %'LABEL'%",
                "    while (%'RECORD'%_r%'LEVEL'%.next()) {",
                "      %'RECORD'%[0].set(",
                "        %'+RECORD-FIELD-VALUES'%",
                "      );",
                "      %'+STATEMENTS'%",
                "    }",
                "  } catch (SQLException e) {",
                "    Server.log(e);",
                "    throw new SQL_ERROR(e.getMessage());",
                // no Statement.close() call in a finally clause: it is done right after the
                // outermost loop
                "  }",
                "}"
            };

    private static String[] tmplStmtForStaticSqlLoop_inLoop_usingRef =
            new String[] {
                "{ // for loop with static SQL",
                "  PreparedStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "  try {",
                "    %'RECORD-CLASS'%[] %'RECORD'% = new %'RECORD-CLASS'%[] { new %'RECORD-CLASS'%() };",
                "    pstmt_%'SQL-SERIAL-NO'% = pstmtRef_%'SQL-SERIAL-NO'%[0];",
                "    if (pstmt_%'SQL-SERIAL-NO'% == null) {",
                // check if it is null to prepare the statement only once in the loop
                "      String sql_%'LEVEL'% =",
                "        %'+SQL'%;",
                "      pstmt_%'SQL-SERIAL-NO'% = conn.prepareStatement(sql_%'LEVEL'%);",
                "      pstmtRef_%'SQL-SERIAL-NO'%[0] = pstmt_%'SQL-SERIAL-NO'%;",
                "    }",
                "    %'+SET-USED-EXPR'%",
                "    ResultSet %'RECORD'%_r%'LEVEL'% = pstmt_%'SQL-SERIAL-NO'%.executeQuery();",
                "    %'LABEL'%",
                "    while (%'RECORD'%_r%'LEVEL'%.next()) {",
                "      %'RECORD'%[0].set(",
                "        %'+RECORD-FIELD-VALUES'%",
                "      );",
                "      %'+STATEMENTS'%",
                "    }",
                "  } catch (SQLException e) {",
                "    Server.log(e);",
                "    throw new SQL_ERROR(e.getMessage());",
                // no Statement.close() call in a finally clause: it is done right after the
                // outermost loop
                "  }",
                "}"
            };

    @Override
    public CodeToResolve visitStmtForStaticSqlLoop(StmtForStaticSqlLoop node) {

        Type recTy = node.record.type();
        assert recTy instanceof TypeRecord;

        String[] recordSetArgs =
                getRecordSetArgs(node.record.name, (TypeRecord) recTy, node.record.scope.level);
        Object setUsedExpr = getSetUsedExpr(node.usedExprList);

        String[] template =
                !node.reachableFromLoop
                        ? tmplStmtForStaticSqlLoop_notInLoop
                        : node.usingRef()
                                ? tmplStmtForStaticSqlLoop_inLoop_usingRef
                                : tmplStmtForStaticSqlLoop_inLoop_notUsingRef;
        CodeTemplate ret =
                new CodeTemplate(
                        "StmtForSqlLoop",
                        Misc.getLineColumnOf(node.ctx),
                        template,
                        "%'SQL-SERIAL-NO'%",
                        Integer.toString(node.sqlSerialNo),
                        "%'RECORD-CLASS'%",
                        node.record.type().javaCode,
                        "%'+SQL'%",
                        visit(node.sql),
                        "%'+SET-USED-EXPR'%",
                        setUsedExpr,
                        "%'RECORD'%",
                        node.record.name,
                        "%'LABEL'%",
                        node.label == null ? "" : node.label + "_%'LEVEL'%:",
                        "%'+RECORD-FIELD-VALUES'%",
                        recordSetArgs,
                        "%'LEVEL'%",
                        Integer.toString(node.record.scope.level),
                        "%'+STATEMENTS'%",
                        visitNodeList(node.stmts));
        return ret;
    }

    // -------------------------------------------------------------------------
    // StmtGlobalProcCall
    //

    private static String[] tmplStmtGlobalProcCall_notInLoop =
            new String[] {
                "new Object() { // global procedure call: %'PROC-NAME'%",
                "  void invoke(%'PARAMETERS'%) {",
                "    CallableStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "    try {",
                "      pstmt_%'SQL-SERIAL-NO'% = conn.prepareCall(\"%'DYNAMIC-SQL'%\");",
                "      %'+SET-GLOBAL-PROC-ARGS'%",
                "      pstmt_%'SQL-SERIAL-NO'%.execute();",
                "      %'+UPDATE-GLOBAL-PROC-OUT-ARGS'%",
                "    } catch (SQLException e) {",
                "      Server.log(e);",
                "      throw new SQL_ERROR(e.getMessage());",
                "    } finally {",
                "      if (pstmt_%'SQL-SERIAL-NO'% != null) {",
                "        try {",
                "          pstmt_%'SQL-SERIAL-NO'%.close();",
                "        } catch (SQLException e) {",
                "          throw new SQL_ERROR(e.getMessage());",
                "        }",
                "      }",
                "    }",
                "  }",
                "}.invoke(",
                "  %'+ARGUMENTS'%",
                ");"
            };

    private static String[] tmplStmtGlobalProcCall_inLoop =
            new String[] {
                "new Object() { // global procedure call: %'PROC-NAME'%",
                "  void invoke(%'PARAMETERS'%) {",
                "    CallableStatement pstmt_%'SQL-SERIAL-NO'% = null;",
                "    try {",
                "      pstmt_%'SQL-SERIAL-NO'% = pstmtRef_%'SQL-SERIAL-NO'%[0];",
                "      if (pstmt_%'SQL-SERIAL-NO'% == null) {",
                // check if it is null to prepare the statement only once in the loop
                "        pstmt_%'SQL-SERIAL-NO'% = conn.prepareCall(\"%'DYNAMIC-SQL'%\");",
                "        pstmtRef_%'SQL-SERIAL-NO'%[0] = pstmt_%'SQL-SERIAL-NO'%;",
                "      }",
                "      %'+SET-GLOBAL-PROC-ARGS'%",
                "      pstmt_%'SQL-SERIAL-NO'%.execute();",
                "      %'+UPDATE-GLOBAL-PROC-OUT-ARGS'%",
                "    } catch (SQLException e) {",
                "      Server.log(e);",
                "      throw new SQL_ERROR(e.getMessage());",
                // no Statement.close() call in a finally clause: it is done right after the
                // outermost loop
                "    }",
                "  }",
                "}.invoke(",
                "  %'+ARGUMENTS'%",
                ");"
            };

    // direct call to the generated Java class of a PL/CSQL routine/package member
    private static String[] tmplStmtGlobalProcCall_direct =
            new String[] {
                "new Object() { // global procedure call (direct): %'PROC-NAME'%",
                "  void invoke(%'PARAMETERS'%) {",
                "    %'+AUTH-CHECK'%",
                "    %'+ALLOC-COERCED-OUT-ARGS'%",
                // TODO: evaluate the direct access of the target class
                // "    %'TARGET-CLASS'%.%'METHOD-NAME'%(%'ARGS'%);",
                "    if (%'DCC'%.method[%'METHOD-SLOT'%] == null) {",
                "      %'DCC'%.method[%'METHOD-SLOT'%] = reflectMethod(%'DCC'%.targetClass[%'TARGET-CLASS-SLOT'%], \"%'METHOD-NAME'%\", %'PARAM-CLASSES'%);",
                "    }",
                "    if (\"%'CURRENT-OWNER'%\".equals(%'DCC'%.ownerName[%'TARGET-CLASS-SLOT'%])) {",
                "      invokeMethod(%'DCC'%.method[%'METHOD-SLOT'%], %'ARGS'%);",
                "    } else {",
                "      pushExecRight(%'DCC'%.ownerName[%'TARGET-CLASS-SLOT'%]);",
                "      try {",
                "        invokeMethod(%'DCC'%.method[%'METHOD-SLOT'%], %'ARGS'%);",
                "      } finally {",
                "        popExecRight();",
                "      }",
                "    }",
                "    %'+UPDATE-OUT-ARGS'%",
                "  }",
                "}.invoke(",
                "  %'+ARGUMENTS'%",
                ");"
            };

    @Override
    public CodeToResolve visitStmtGlobalProcCall(StmtGlobalProcCall node) {

        assert node.decl != null;

        if (!Misc.isEmptyStr(node.targetClass) && !node.usesDefaultArg) {
            // PL/CSQL target call without using default arguments: call the method of its generated
            // Java class directly (same package, so the simple class name is enough)

            int paramSize = node.decl.paramList.nodes.size();
            String wrapperParam = getCallWrapperParam(paramSize, node.args, node.decl.paramList);
            LocalCallCodeSnippets code =
                    getLocalCallCodeSnippets(paramSize, node.args, node.decl.paramList);

            int targetClassSlot = getTargetClassSlot(node.targetClass);
            int methodSlot = getMethodSlot(node.targetClass, node.uniqueName);

            return new CodeTemplate(
                    "StmtGlobalProcCall (direct)",
                    Misc.getLineColumnOf(node.ctx),
                    tmplStmtGlobalProcCall_direct,
                    "%'PROC-NAME'%",
                    node.name,
                    "%'+AUTH-CHECK'%",
                    getAuthCheckCode(node.targetClass, node.uniqueName),
                    "%'DCC'%",
                    dccVar,
                    // TODO: evaluate the direct access of the target class, which is not used now
                    // because
                    // it does not cope with recompilation of the callee as is.
                    // "%'TARGET-CLASS'%",
                    // node.targetClass,
                    "%'METHOD-NAME'%",
                    simpleName(node.name),
                    "%'CURRENT-OWNER'%",
                    unitOwner,
                    "%'TARGET-CLASS-SLOT'%",
                    Integer.toString(targetClassSlot),
                    "%'METHOD-SLOT'%",
                    Integer.toString(methodSlot),
                    "%'PARAMETERS'%",
                    wrapperParam,
                    "%'PARAM-CLASSES'%",
                    paramSize == 0
                            ? "(Class<?>[]) null"
                            : getParamClasses(paramSize, node.decl.paramList),
                    "%'+ALLOC-COERCED-OUT-ARGS'%",
                    code.allocCoercedOutArgs,
                    "%'ARGS'%",
                    paramSize == 0
                            ? "(Object[]) null"
                            : ("new Object[] {" + code.argsToLocal + "}"),
                    "%'+UPDATE-OUT-ARGS'%",
                    code.updateOutArgs,
                    "%'+ARGUMENTS'%",
                    visitArguments(node.args, node.decl.paramList, true));
        }

        // Java SP target: call through a SQL CALL statement (unchanged)
        int argSize = node.args.nodes.size();
        String dynSql = String.format("call %s(%s)", node.name, getQuestionMarks(argSize));
        String wrapperParam = getCallWrapperParam(argSize, node.args, node.decl.paramList);
        GlobalCallCodeSnippets code =
                getGlobalCallCodeSnippets(argSize, 1, node.args, node.decl.paramList);

        return new CodeTemplate(
                "StmtGlobalProcCall",
                Misc.getLineColumnOf(node.ctx),
                node.reachableFromLoop
                        ? tmplStmtGlobalProcCall_inLoop
                        : tmplStmtGlobalProcCall_notInLoop,
                "%'PROC-NAME'%",
                node.name,
                "%'DYNAMIC-SQL'%",
                dynSql,
                "%'PARAMETERS'%",
                wrapperParam,
                "%'+SET-GLOBAL-PROC-ARGS'%",
                code.setArgs,
                "%'+UPDATE-GLOBAL-PROC-OUT-ARGS'%",
                code.updateOutArgs,
                "%'SQL-SERIAL-NO'%",
                Integer.toString(node.sqlSerialNo),
                "%'+ARGUMENTS'%",
                visitArguments(node.args, node.decl.paramList, false));
    }

    // -------------------------------------------------------------------------
    // StmtIf
    //

    private static String[] tmplStmtIfWithoutElse = new String[] {"%'+COND-PARTS'%"};

    private static String[] tmplStmtIfWithElse =
            new String[] {"%'+COND-PARTS'% else {", "  %'+ELSE-PART'%", "}"};

    @Override
    public CodeToResolve visitStmtIf(StmtIf node) {
        if (node.forIfStmt && node.elsePart == null) {

            return new CodeTemplate(
                    "StmtIf",
                    Misc.UNKNOWN_LINE_COLUMN,
                    tmplStmtIfWithoutElse,
                    "%'+COND-PARTS'%",
                    visitNodeList(node.condStmtParts).setDelimiter(" else"));
        } else {

            Object elsePart =
                    node.elsePart == null
                            ? "throw new CASE_NOT_FOUND();"
                            : visitNodeList(node.elsePart);

            return new CodeTemplate(
                    "StmtIf",
                    Misc.getLineColumnOf(node.ctx),
                    tmplStmtIfWithElse,
                    "%'+COND-PARTS'%",
                    visitNodeList(node.condStmtParts).setDelimiter(" else"),
                    "%'+ELSE-PART'%",
                    elsePart);
        }
    }

    // -------------------------------------------------------------------------
    // StmtLocalProcCall
    //

    private static String[] tmplStmtLocalProcCall =
            new String[] {
                "new Object() { // local procedure call: %'PROC-NAME'%",
                "  void invoke(%'PARAMETERS'%) {",
                "    %'+ALLOC-COERCED-OUT-ARGS'%",
                "    %'CALLEE'%(%'ARGS'%);",
                "    %'+UPDATE-OUT-ARGS'%",
                "  }",
                "}.invoke(",
                "  %'+ARGUMENTS'%",
                ");"
            };

    @Override
    public CodeToResolve visitStmtLocalProcCall(StmtLocalProcCall node) {

        assert node.decl != null;

        int paramSize = node.decl.paramList.nodes.size();
        String wrapperParam = getCallWrapperParam(paramSize, node.args, node.decl.paramList);
        LocalCallCodeSnippets code =
                getLocalCallCodeSnippets(paramSize, node.args, node.decl.paramList);
        String callee = getLocalCallee(node.decl, node.prefixDeclBlock);

        return Misc.isEmpty(node.decl.paramList)
                ? new CodeTemplate(
                        "StmtLocalProcCall",
                        Misc.getLineColumnOf(node.ctx),
                        callee + "(" + getLocalCallArgs(node.decl, "") + ");")
                : new CodeTemplate(
                        "StmtLocalProcCall",
                        Misc.getLineColumnOf(node.ctx),
                        tmplStmtLocalProcCall,
                        "%'CALLEE'%",
                        callee,
                        "%'PROC-NAME'%",
                        node.name,
                        "%'PARAMETERS'%",
                        wrapperParam,
                        "%'+ALLOC-COERCED-OUT-ARGS'%",
                        code.allocCoercedOutArgs,
                        "%'ARGS'%",
                        getLocalCallArgs(node.decl, code.argsToLocal),
                        "%'+UPDATE-OUT-ARGS'%",
                        code.updateOutArgs,
                        "%'+ARGUMENTS'%",
                        visitArguments(node.args, node.decl.paramList, true));
    }

    @Override
    public CodeToResolve visitStmtNull(StmtNull node) {
        return new CodeTemplate("StmtNull", Misc.UNKNOWN_LINE_COLUMN, ";");
    }

    // -------------------------------------------------------------------------
    // StmtOpenFor
    //

    private static String[] tmplStmtOpenForWithHV =
            new String[] {
                "{ // %'KIND'% open-for statement",
                "  %'REF-CURSOR'% = new Query(",
                "    %'+QUERY'%,",
                "    %'DYNAMIC'%);",
                "  %'REF-CURSOR'%.open(conn, null, new Object[] {",
                "    %'+HOST-EXPRS'% });",
                "}"
            };

    private static String[] tmplStmtOpenForWithoutHV =
            new String[] {
                "{ // %'KIND'% open-for statement",
                "  %'REF-CURSOR'% = new Query(",
                "    %'+QUERY'%,",
                "    %'DYNAMIC'%);",
                "  %'REF-CURSOR'%.open(conn, null);",
                "}"
            };

    private CodeToResolve visitStmtOpenFor(StmtOpenFor node) {

        if (node.usedExprList == null || node.usedExprList.size() == 0) {
            return new CodeTemplate(
                    "StmtOpenFor",
                    Misc.getLineColumnOf(node.ctx),
                    tmplStmtOpenForWithoutHV,
                    "%'KIND'%",
                    node.dynamic ? "dynamic" : "static",
                    "%'REF-CURSOR'%",
                    node.id.javaCode(),
                    "%'+QUERY'%",
                    visit(node.sql),
                    "%'DYNAMIC'%",
                    node.dynamic ? "true" : "false");
        } else {

            CodeTemplateList hostExprs = new CodeTemplateList();
            for (Expr e : node.usedExprList) {
                hostExprs.addElement((CodeTemplate) visit(e));
            }

            return new CodeTemplate(
                    "StmtOpenFor",
                    Misc.getLineColumnOf(node.ctx),
                    tmplStmtOpenForWithHV,
                    "%'KIND'%",
                    node.dynamic ? "dynamic" : "static",
                    "%'REF-CURSOR'%",
                    node.id.javaCode(),
                    "%'+QUERY'%",
                    visit(node.sql),
                    "%'DYNAMIC'%",
                    node.dynamic ? "true" : "false",
                    "%'+HOST-EXPRS'%",
                    hostExprs.setDelimiter(","));
        }
    }

    @Override
    public CodeToResolve visitStmtOpenForStatic(StmtOpenForStatic node) {
        return visitStmtOpenFor(node);
    }

    @Override
    public CodeToResolve visitStmtOpenForDynamic(StmtOpenForDynamic node) {
        return visitStmtOpenFor(node);
    }

    // -------------------------------------------------------------------------
    // StmtRaise
    //

    @Override
    public CodeToResolve visitStmtRaise(StmtRaise node) {

        String code;
        if (node.exName == null) {
            code = "throw e" + node.exHandlerDepth + ";";
        } else {
            String block = node.exName.prefixDeclBlock ? node.exName.decl.scope.block + "." : "";
            code = String.format("throw %s new %s();", block, node.exName.name);
        }

        return new CodeTemplate("StmtRaise", Misc.getLineColumnOf(node.ctx), code);
    }

    // -------------------------------------------------------------------------
    // StmtRaiseAppErr
    //

    private static String[] tmplStmtRaiseAppErr =
            new String[] {"throw new $APP_ERROR(", "  %'+ERR-CODE'%,", "  %'+ERR-MSG'%);"};

    @Override
    public CodeToResolve visitStmtRaiseAppErr(StmtRaiseAppErr node) {

        return new CodeTemplate(
                "StmtRaiseAppErr",
                Misc.getLineColumnOf(node.ctx),
                tmplStmtRaiseAppErr,
                "%'+ERR-CODE'%",
                visit(node.errCode),
                "%'+ERR-MSG'%",
                visit(node.errMsg));
    }

    // -------------------------------------------------------------------------
    // StmtReturn
    //

    private static String[] tmplStmtReturn = new String[] {"return", "  %'+RETVAL'%;"};

    @Override
    public CodeToResolve visitStmtReturn(StmtReturn node) {
        if (node.retVal == null) {
            return new CodeTemplate("StmtReturn", Misc.UNKNOWN_LINE_COLUMN, "return;");
        } else {
            return new CodeTemplate(
                    "StmtReturn",
                    Misc.UNKNOWN_LINE_COLUMN,
                    tmplStmtReturn,
                    "%'+RETVAL'%",
                    visit(node.retVal));
        }
    }

    // -------------------------------------------------------------------------
    // StmtRollback
    //

    private static String[] tmplStmtRollback =
            new String[] {
                "try {",
                "  conn.rollback();",
                "  sql_rowcount[0] = 0L;",
                "} catch (SQLException e) {",
                "  Server.log(e);",
                "  throw new SQL_ERROR(e.getMessage());",
                "}"
            };

    @Override
    public CodeToResolve visitStmtRollback(StmtRollback node) {
        return new CodeTemplate("StmtRollback", Misc.getLineColumnOf(node.ctx), tmplStmtRollback);
    }

    // -------------------------------------------------------------------------
    // StmtWhileLoop
    //

    private static String[] tmplStmtWhileLoop =
            new String[] {
                "%'OPT-LABEL'%",
                "while (Boolean.TRUE.equals(",
                "    %'+EXPRESSION'%)) {",
                "  %'+STATEMENTS'%",
                "}"
            };

    @Override
    public CodeToResolve visitStmtWhileLoop(StmtWhileLoop node) {

        CodeTemplate ret =
                new CodeTemplate(
                        "StmtWhileLoop",
                        Misc.UNKNOWN_LINE_COLUMN,
                        tmplStmtWhileLoop,
                        "%'OPT-LABEL'%",
                        node.declLabel == null ? "" : node.declLabel.javaCode(),
                        "%'+EXPRESSION'%",
                        node.cond instanceof ExprTrue ? "opNot(Boolean.FALSE)" : visit(node.cond),
                        "%'+STATEMENTS'%",
                        visitNodeList(node.stmts));
        return ret;
    }

    // -------------------------------------------------------------------------
    // Body
    //

    private static String[] tmplBody =
            new String[] {
                "try {",
                "  try {", // convert every exception from the STATEMENTS into PlcsqlRuntimeError
                "    %'+STATEMENTS'%",
                "  } catch (PlcsqlRuntimeError e) {",
                "    throw e;",
                "  } catch (OutOfMemoryError e) {",
                "    Server.log(e);",
                "    STORAGE_ERROR ee = new STORAGE_ERROR();",
                "    ee.initCause(e);",
                "    throw ee;",
                "  } catch (Throwable e) {",
                "    Server.log(e);",
                "    PROGRAM_ERROR ee = new PROGRAM_ERROR();",
                "    ee.initCause(e);",
                "    throw ee;",
                "  }",
                "}",
                "%'+CATCHES'%"
            };

    @Override
    public CodeToResolve visitBody(Body node) {

        return node.exHandlers.nodes.size() == 0
                ? visitNodeList(node.stmts)
                : new CodeTemplate(
                        "Body",
                        Misc.UNKNOWN_LINE_COLUMN,
                        tmplBody,
                        "%'+STATEMENTS'%",
                        visitNodeList(node.stmts),
                        "%'+CATCHES'%",
                        visitNodeList(node.exHandlers));
    }

    // -------------------------------------------------------------------------
    // ExHandler
    //

    private static String[] tmplExHandler =
            new String[] {"catch (%'EXCEPTIONS'% e%'DEPTH'%) {", "  %'+STATEMENTS'%", "}"};

    @Override
    public CodeToResolve visitExHandler(ExHandler node) {

        boolean first = true;
        StringBuffer sbuf = new StringBuffer();
        for (ExName ex : node.exNames) {

            if (first) {
                first = false;
            } else {
                sbuf.append(" | ");
            }

            if ("OTHERS".equals(ex.name)) {
                sbuf.append("PlcsqlRuntimeError");
            } else if (ex.prefixDeclBlock) {
                sbuf.append("Decl_of_" + ex.decl.scope.block + "." + ex.name);
            } else {
                sbuf.append(ex.name);
            }
        }

        return new CodeTemplate(
                "ExHandler",
                Misc.UNKNOWN_LINE_COLUMN,
                tmplExHandler,
                "%'EXCEPTIONS'%",
                sbuf.toString(),
                "%'DEPTH'%",
                Integer.toString(node.depth),
                "%'+STATEMENTS'%",
                visitNodeList(node.stmts));
    }

    @Override
    public CodeToResolve visitExName(ExName node) {
        // depends on the context in which this node is located and must not be called directly
        throw new RuntimeException("unreachable");
    }

    @Override
    public CodeToResolve visitTypeSpec(TypeSpec node) {
        // TypeSpecs are not visited
        throw new RuntimeException("unreachable");
    }

    @Override
    public CodeToResolve visitTypeSpecPercent(TypeSpecPercent node) {
        // TypeSpecs are not visited
        throw new RuntimeException("unreachable");
    }

    // -------------------------------------------------------------------------
    // CaseExpr
    //

    private static String[] tmplCaseExpr =
            new String[] {
                "Boolean.TRUE.equals(opEq%'OP-EXTENSION'%(selector,",
                "    %'+VALUE'%)) ?",
                "  %'+EXPRESSION'% :"
            };

    @Override
    public CodeToResolve visitCaseExpr(CaseExpr node) {

        return new CodeTemplate(
                "CaseExpr",
                Misc.getLineColumnOf(node.ctx),
                tmplCaseExpr,
                "%'OP-EXTENSION'%",
                node.opExtension,
                "%'+VALUE'%",
                visit(node.val),
                "%'+EXPRESSION'%",
                visit(node.expr));
    }

    // -------------------------------------------------------------------------
    // CaseStmt
    //

    private static String[] tmplCaseStmt =
            new String[] {
                "if (Boolean.TRUE.equals(opEq%'OP-EXTENSION'%(selector_%'LEVEL'%,",
                "    %'+VALUE'%))) {",
                "  %'+STATEMENTS'%",
                "}"
            };

    @Override
    public CodeToResolve visitCaseStmt(CaseStmt node) {

        return new CodeTemplate(
                "CaseStmt",
                Misc.getLineColumnOf(node.ctx),
                tmplCaseStmt,
                "%'OP-EXTENSION'%",
                node.opExtension,
                "%'+VALUE'%",
                visit(node.val),
                "%'+STATEMENTS'%",
                visitNodeList(node.stmts));
    }

    // -------------------------------------------------------------------------
    // CondExpr
    //

    private static String[] tmplCondExpr =
            new String[] {"Boolean.TRUE.equals(", "    %'+CONDITION'%) ?", "  %'+EXPRESSION'% :"};

    @Override
    public CodeToResolve visitCondExpr(CondExpr node) {

        return new CodeTemplate(
                "CondExpr",
                Misc.UNKNOWN_LINE_COLUMN,
                tmplCondExpr,
                "%'+CONDITION'%",
                visit(node.cond),
                "%'+EXPRESSION'%",
                visit(node.expr));
    }

    // -------------------------------------------------------------------------
    // CondStmt
    //

    private static String[] tmplCondStmt =
            new String[] {
                "if (Boolean.TRUE.equals(", "    %'+CONDITION'%)) {", "  %'+STATEMENTS'%", "}"
            };

    @Override
    public CodeToResolve visitCondStmt(CondStmt node) {

        return new CodeTemplate(
                "CondStmt",
                Misc.UNKNOWN_LINE_COLUMN,
                tmplCondStmt,
                "%'+CONDITION'%",
                visit(node.cond),
                "%'+STATEMENTS'%",
                visitNodeList(node.stmts));
    }

    interface CodeToResolve {
        void resolve(int indentLevel, List<String> codeLines, StringBuilder codeRangeMarkers);
    }

    // -----------------------------------------------------------------
    // Private
    // -----------------------------------------------------------------

    private static final int[] POSITION_IGNORED = new int[] {-1, -1};
    private static final String[] DUMMY_STRING_ARRAY = new String[0];

    // -----------------------------------------------------------------

    private static String[] tmplDupCursorArg =
            new String[] {"Object a%'INDEX'%_%'LEVEL'% =", "  %'+ARG'%;"};

    private Object getDupCursorArgs(NodeList<Expr> args, int[] paramRefCounts) {

        CodeTemplateList ret = new CodeTemplateList();

        int size = paramRefCounts.length;
        for (int i = 0; i < size; i++) {

            if (paramRefCounts[i] > 1) {

                Expr arg = args.nodes.get(i);
                ret.addElement(
                        new CodeTemplate(
                                "duplicate cursor argument",
                                Misc.UNKNOWN_LINE_COLUMN,
                                tmplDupCursorArg,
                                "%'INDEX'%",
                                Integer.toString(i),
                                "%'+ARG'%",
                                visit(arg)));
            }
        }

        return ret.elements.isEmpty() ? "" : ret;
    }

    public CodeTemplateList getHostExprs(
            ExprId cursor, NodeList<Expr> args, int[] paramNumOfHostExpr, int[] paramRefCounts) {

        int size = paramNumOfHostExpr.length;
        assert size > 0;

        DeclCursor decl = (DeclCursor) cursor.decl;
        ArrayList<Expr> hostExprs = new ArrayList<>(decl.staticSql.hostExprs.keySet());
        assert size == hostExprs.size();

        CodeTemplateList ret = new CodeTemplateList();
        for (int i = 0; i < size; i++) {

            int m = paramNumOfHostExpr[i];
            if (m > 0) {
                int k = m - 1;
                if (paramRefCounts[k] > 1) {
                    // parameter-k appears more than once in the select statement
                    ret.addElement(
                            new CodeTemplate(
                                    "dup cursor argument for host expressions",
                                    Misc.UNKNOWN_LINE_COLUMN, // inserted by the compiler
                                    "a" + k + "_%'LEVEL'%"));
                } else {
                    assert paramRefCounts[k] == 1;
                    ret.addElement((CodeTemplate) visit(args.nodes.get(k)));
                }
            } else {
                Expr e = hostExprs.get(i);
                if (e instanceof ExprId) {
                    ExprId var = (ExprId) e;
                    assert var.decl != null;
                    var.prefixDeclBlock = var.decl.scope.declDone;
                }
                ret.addElement((CodeTemplate) visit(e));
            }
        }

        return ret.setDelimiter(",");
    }

    private CodeTemplateList visitArguments(
            NodeList<Expr> args, NodeList<DeclParam> paramList, boolean local) {

        assert args != null;
        assert paramList != null;

        int paramCnt = paramList.nodes.size();
        int argsCnt = args.nodes.size();
        assert argsCnt <= paramCnt;

        CodeTemplateList ret = new CodeTemplateList();

        int i = 0;
        for (Expr a : args.nodes) {

            CodeTemplate tmpl;
            DeclParam dp = paramList.nodes.get(i);
            if (dp instanceof DeclParamOut) {
                assert a instanceof ExprId; // by a previous check
                tmpl =
                        new CodeTemplate(
                                "to OUT",
                                Misc.UNKNOWN_LINE_COLUMN,
                                ((ExprId) a).javaCodeForOutParam());
            } else {
                tmpl = (CodeTemplate) visit(a);
            }

            ret.addElement(tmpl);
            i++;
        }
        if ((argsCnt < paramCnt) && local) {
            while (i < paramCnt) {

                DeclParam dp = paramList.nodes.get(i);
                assert dp.hasDefault();
                DeclParamIn dpi = (DeclParamIn) dp;
                ret.addElement((CodeTemplate) visit(dpi.defaultVal));

                i++;
            }
        }

        return ret.setDelimiter(",");
    }

    private static String[] getNullifyOutParamCode(NodeList<DeclParam> paramList) {

        List<String> ret = new LinkedList<>();

        for (DeclParam dp : paramList.nodes) {
            if (dp instanceof DeclParamOut && !((DeclParamOut) dp).alsoIn) {
                if (dp.typeSpec.type instanceof TypeRecord) {
                    // a record OUT parameter is only for local or direct calls, which pass null
                    ret.add(
                            String.format(
                                    "%s[0] = new %s();",
                                    ((DeclParamOut) dp).name, dp.typeSpec.type.javaCode));
                } else {
                    ret.add(String.format("%s[0] = null;", ((DeclParamOut) dp).name));
                }
            }
        }

        return ret.toArray(DUMMY_STRING_ARRAY);
    }

    private static String[] getCheckInoutParamCode(NodeList<DeclParam> paramList) {

        List<String> ret = new LinkedList<>();

        for (DeclParam dp : paramList.nodes) {
            if (dp instanceof DeclParamOut
                    && ((DeclParamOut) dp).alsoIn
                    && dp.typeSpec.type instanceof TypeNumeric) {
                String name = ((DeclParamOut) dp).name;
                TypeNumeric tn = (TypeNumeric) dp.typeSpec.type;
                ret.add(
                        String.format(
                                "%s[0] = checkPrecision(%d, (short) %d, %s[0]);",
                                name, tn.precision, tn.scale, name));
            }
        }

        return ret.toArray(DUMMY_STRING_ARRAY);
    }

    private static String getQuestionMarks(int n) {
        StringBuffer sbuf = new StringBuffer();
        boolean first = true;
        for (int i = 0; i < n; i++) {

            if (first) {
                first = false;
            } else {
                sbuf.append(", ");
            }

            sbuf.append("?");
        }

        return sbuf.toString();
    }

    // -------------------------------------------------------------------------
    // set used values
    //

    private static final String[] tmplSetObject =
            new String[] {"pstmt_%'SQL-SERIAL-NO'%.setObject(%'INDEX'%,", "  %'+VALUE'%", ");"};

    private Object getSetUsedExpr(List<? extends Expr> exprList) {

        if (exprList == null || exprList.size() == 0) {
            return "";
        }

        CodeTemplateList ret = new CodeTemplateList();

        int size = exprList.size();
        for (int i = 0; i < size; i++) {
            Expr expr = exprList.get(i);

            CodeTemplate tmpl =
                    new CodeTemplate(
                            "used values",
                            Misc.getLineColumnOf(expr.ctx),
                            tmplSetObject,
                            "%'INDEX'%",
                            Integer.toString(i + 1),
                            "%'+VALUE'%",
                            visit(expr));
            ret.addElement(tmpl);
        }

        return ret;
    }

    // -------------------------------------------------------------------------
    //

    private static final String[] tmplDeclBlock =
            new String[] {
                "class Decl_of_%'BLOCK'% {",
                "  Decl_of_%'BLOCK'%() {};",
                "  %'+DECLARATIONS'%",
                "}",
                "Decl_of_%'BLOCK'% %'BLOCK'% = new Decl_of_%'BLOCK'%();"
            };

    private static final String[] tmplCastCoercion = new String[] {"(%'TYPE'%)", "  %'+EXPR'%"};
    private static final String[] tmplConvCoercion =
            new String[] {"conv%'SRC-TYPE'%To%'DST-TYPE'%(", "  %'+EXPR'%)"};
    private static final String[] tmplCoerceAndCheckPrec =
            new String[] {"checkPrecision(%'PREC'%, (short) %'SCALE'%,", "  %'+EXPR'%)"};
    private static final String[] tmplCoerceAndCheckStrLength =
            new String[] {"checkStrLength(%'IS-CHAR'%, %'LENGTH'%,", "  %'+EXPR'%)"};
    private static final String[] tmplNullToRecord =
            new String[] {
                "new %'DST-RECORD'%().setNull(", "  %'+EXPR'%)",
            };
    private static final String[] tmplRecordToRecord =
            new String[] {
                "setFieldsOf%'SRC-RECORD'%_To_%'DST-RECORD'%(",
                "  %'+EXPR'%,",
                "  new %'DST-RECORD'%())"
            };

    private CodeToResolve applyCoercion(Coercion c, CodeTemplate exprCode, ParserRuleContext ctx) {

        if (c == null || c instanceof Coercion.Identity) {
            return exprCode;
        } else {

            if (c instanceof Coercion.Cast) {
                Coercion.Cast cast = (Coercion.Cast) c;
                return new CodeTemplate(
                        "cast coercion",
                        Misc.UNKNOWN_LINE_COLUMN,
                        tmplCastCoercion,
                        "%'TYPE'%",
                        getJavaCodeOfType(cast.dst),
                        "%'+EXPR'%",
                        exprCode);
            } else if (c instanceof Coercion.Conversion) {
                Coercion.Conversion conv = (Coercion.Conversion) c;
                int[] exprPlcsqlPos = Misc.getLineColumnOf(ctx);

                return new CodeTemplate(
                        "conversion coercion",
                        exprPlcsqlPos,
                        tmplConvCoercion,
                        "%'SRC-TYPE'%",
                        Type.getTypeByIdx(conv.src.idx).plcName,
                        "%'DST-TYPE'%",
                        Type.getTypeByIdx(conv.dst.idx).plcName,
                        "%'+EXPR'%",
                        exprCode);
            } else if (c instanceof Coercion.CoerceAndCheckPrecision) {
                Coercion.CoerceAndCheckPrecision checkPrec = (Coercion.CoerceAndCheckPrecision) c;
                int[] exprPlcsqlPos = Misc.getLineColumnOf(ctx);

                return new CodeTemplate(
                        "coerce and check precision",
                        exprPlcsqlPos,
                        tmplCoerceAndCheckPrec,
                        "%'PREC'%",
                        Integer.toString(checkPrec.prec),
                        "%'SCALE'%",
                        Short.toString(checkPrec.scale),
                        "%'+EXPR'%",
                        applyCoercion(checkPrec.c, exprCode, ctx));
            } else if (c instanceof Coercion.CoerceAndCheckStrLength) {
                Coercion.CoerceAndCheckStrLength checkStrLen = (Coercion.CoerceAndCheckStrLength) c;
                int[] exprPlcsqlPos = Misc.getLineColumnOf(ctx);

                return new CodeTemplate(
                        "coerce and check precision",
                        exprPlcsqlPos,
                        tmplCoerceAndCheckStrLength,
                        "%'IS-CHAR'%",
                        checkStrLen.isChar ? "true" : "false",
                        "%'LENGTH'%",
                        Integer.toString(checkStrLen.length),
                        "%'+EXPR'%",
                        applyCoercion(checkStrLen.c, exprCode, ctx));
            } else if (c instanceof Coercion.NullToRecord) {
                Coercion.NullToRecord nullToRec = (Coercion.NullToRecord) c;
                int[] exprPlcsqlPos = Misc.getLineColumnOf(ctx);

                return new CodeTemplate(
                        "null to record coercion",
                        exprPlcsqlPos,
                        tmplNullToRecord,
                        "%'DST-RECORD'%",
                        nullToRec.dst.javaCode,
                        "%'+EXPR'%",
                        exprCode);
            } else if (c instanceof Coercion.RecordToRecord) {
                Coercion.RecordToRecord recToRec = (Coercion.RecordToRecord) c;
                int[] exprPlcsqlPos = Misc.getLineColumnOf(ctx);

                return new CodeTemplate(
                        "record to record coercion",
                        exprPlcsqlPos,
                        tmplRecordToRecord,
                        "%'SRC-RECORD'%",
                        recToRec.src.javaCode,
                        "%'DST-RECORD'%",
                        recToRec.dst.javaCode,
                        "%'+EXPR'%",
                        exprCode);
            } else {
                throw new RuntimeException("unreachable");
            }
        }
    }

    private static class CodeTemplateList implements CodeToResolve {

        boolean resolved;
        final List<CodeTemplate> elements;
        String delimiter;

        CodeTemplateList() {
            elements = new ArrayList<>();
        }

        void addElement(CodeTemplate element) { // NOTE: CodeTemplate, not CodeToResolve
            assert element != null;
            elements.add(element);
        }

        CodeTemplateList setDelimiter(String delimiter) {
            this.delimiter = delimiter;
            return this;
        }

        public void resolve(
                int indentLevel, List<String> codeLines, StringBuilder codeRangeMarkers) {

            assert !resolved : "already resolved";

            if (delimiter == null) {
                for (CodeTemplate t : elements) {
                    t.resolve(indentLevel, codeLines, codeRangeMarkers);
                }
            } else {
                boolean first = true;
                for (CodeTemplate t : elements) {
                    if (first) {
                        first = false;
                    } else {
                        int lastIdx = codeLines.size() - 1;
                        assert lastIdx >= 0;
                        codeLines.set(lastIdx, codeLines.get(lastIdx) + delimiter);
                    }
                    t.resolve(indentLevel, codeLines, codeRangeMarkers);
                }
            }

            resolved = true;
        }
    }

    private String getCallWrapperParam(
            int size, NodeList<Expr> args, NodeList<DeclParam> paramList) {

        if (size == 0) {
            return "";
        }

        StringBuffer sbuf = new StringBuffer();
        boolean first = true;
        for (int i = 0; i < size; i++) {

            DeclParam param = paramList.nodes.get(i);

            if (first) {
                first = false;
            } else {
                sbuf.append(", ");
            }

            if (param instanceof DeclParamOut) {
                ExprId id = (ExprId) args.nodes.get(i);
                DeclIdTypeDeclared declId = (DeclIdTypeDeclared) id.decl;
                sbuf.append(String.format("%s[] o%d", getJavaCodeOfType(declId.typeSpec()), i));
            } else {
                sbuf.append(String.format("%s o%d", getJavaCodeOfType(param.typeSpec), i));
            }
        }

        return sbuf.toString();
    }

    private static class GlobalCallCodeSnippets {
        String[] setArgs;
        String[] updateOutArgs;
    }

    private GlobalCallCodeSnippets getGlobalCallCodeSnippets(
            int size, int argOffset, NodeList<Expr> args, NodeList<DeclParam> paramList) {

        List<String> setArgs = new LinkedList<>();
        List<String> updateOutArgs = new LinkedList<>();

        for (int i = 0; i < size; i++) {

            DeclParam param = paramList.nodes.get(i);

            if (param instanceof DeclParamOut) {

                // fill setArgs
                setArgs.add(
                        String.format(
                                "pstmt_%%'SQL-SERIAL-NO'%%.registerOutParameter(%d, java.sql.Types.OTHER);",
                                i + argOffset));

                ExprId id = (ExprId) args.nodes.get(i);
                Coercion c = id.coercion;
                assert c != null;

                if (((DeclParamOut) param).alsoIn) {
                    String paramVal = "o" + i + "[0]";
                    setArgs.add(
                            String.format(
                                    "pstmt_%%'SQL-SERIAL-NO'%%.setObject(%d, %s);",
                                    i + argOffset, c.javaCode(paramVal)));
                }

                // fill updateOutArgs
                Coercion cRev = c.getReversion(iStore);
                assert cRev != null; // by earlier check
                String outVal =
                        String.format(
                                "(%s) pstmt_%%'SQL-SERIAL-NO'%%.getObject(%d)",
                                getJavaCodeOfType(param.typeSpec), i + argOffset);
                updateOutArgs.add(String.format("o%d[0] = %s;", i, cRev.javaCode(outVal)));

                DeclId declId = id.decl;
                if (declId instanceof DeclVar && ((DeclVar) declId).notNull) {
                    updateOutArgs.add(
                            String.format(
                                    "checkNotNull(o%d[0], \"a not-null variable %s was set NULL by this call\");",
                                    i, id.name));
                }
            } else {
                setArgs.add(
                        String.format(
                                "pstmt_%%'SQL-SERIAL-NO'%%.setObject(%d, o%d);", i + argOffset, i));
            }
        }

        GlobalCallCodeSnippets ret = new GlobalCallCodeSnippets();
        ret.setArgs = setArgs.toArray(DUMMY_STRING_ARRAY);
        ret.updateOutArgs = updateOutArgs.toArray(DUMMY_STRING_ARRAY);
        return ret;
    }

    private static class LocalCallCodeSnippets {
        String[] allocCoercedOutArgs;
        String argsToLocal;
        String[] updateOutArgs;
    }

    private LocalCallCodeSnippets getLocalCallCodeSnippets(
            int size, NodeList<Expr> args, NodeList<DeclParam> paramList) {

        List<String> allocCoercedOutArgs = new LinkedList<>();
        StringBuilder argsToLocal = new StringBuilder();
        List<String> update = new LinkedList<>();

        boolean first = true;
        for (int i = 0; i < size; i++) {

            if (first) {
                first = false;
            } else {
                argsToLocal.append(", ");
            }

            DeclParam param = paramList.nodes.get(i);

            if (param instanceof DeclParamOut) {

                ExprId id = (ExprId) args.nodes.get(i);

                Coercion c = id.coercion;
                assert c != null;

                // Pass a copy, never the caller's variable itself, and write it back only when the
                // callee returns normally: the callee does not change the argument if it ends with
                // an exception, and the value written back is checked against the argument's type
                // (e.g. its length or precision), as in a call through the server.
                // An OUT (not IN OUT) parameter gets no value from the caller.
                // A record of the same type is copied by copy() because the identity coercion
                // would pass the caller's record object itself.
                String paramType = getJavaCodeOfType(param.typeSpec);
                String inVal;
                if (!((DeclParamOut) param).alsoIn) {
                    inVal = "null";
                } else if (param.typeSpec.type instanceof TypeRecord
                        && c instanceof Coercion.Identity) {
                    inVal = "o" + i + "[0].copy()";
                } else {
                    inVal = c.javaCode("o" + i + "[0]");
                }
                allocCoercedOutArgs.add(
                        String.format(
                                "%s[] p%d = new %s[] { %s };", paramType, i, paramType, inVal));

                argsToLocal.append("p" + i);

                Coercion cRev = c.getReversion(iStore);
                assert cRev != null; // by earlier check
                update.add(String.format("o%d[0] = %s;", i, cRev.javaCode("p" + i + "[0]")));

                DeclId declId = id.decl;
                if (declId instanceof DeclVar && ((DeclVar) declId).notNull) {
                    update.add(
                            String.format(
                                    "checkNotNull(o%d[0], \"a not-null variable %s was set NULL by this function call\");",
                                    i, id.name));
                }
            } else {
                argsToLocal.append("o" + i);
            }
        }

        LocalCallCodeSnippets ret = new LocalCallCodeSnippets();
        ret.allocCoercedOutArgs = allocCoercedOutArgs.toArray(DUMMY_STRING_ARRAY);
        ret.argsToLocal = argsToLocal.toString();
        ret.updateOutArgs = update.toArray(DUMMY_STRING_ARRAY);
        return ret;
    }

    private static class CodeTemplate implements CodeToResolve {

        boolean resolved;

        int[] plcsqlPos; // not final: can be cleared later

        final String astNode;
        final String[] template;
        final LinkedHashMap<String, Object> substitutions = new LinkedHashMap<>();
        // key (String) - template hole name
        // value (Object) - String, String[] or CodeToResolve to fill the hole

        CodeTemplate(String astNode, int[] plcsqlPos, String template, Object... pairs) {
            this(astNode, plcsqlPos, new String[] {template}, pairs);
        }

        CodeTemplate(String astNode, int[] plcsqlPos, String[] template, Object... pairs) {

            assert plcsqlPos != null && plcsqlPos.length == 2;
            assert template != null;

            this.astNode = astNode;
            this.plcsqlPos = plcsqlPos;

            int plcsqlLine = plcsqlPos[0];
            int plcsqlColumn = plcsqlPos[1];

            assert (plcsqlLine < 0 && plcsqlColumn < 0) || (plcsqlLine > 0 && plcsqlColumn > 0)
                    : String.format(
                            "%s - line and column numbers of code templates must be positive integers: (%d, %d)",
                            astNode, plcsqlLine, plcsqlColumn);

            for (String s : template) {
                assert s != null;
            }
            this.template = template;

            int len = pairs.length;
            assert len % 2 == 0
                    : astNode
                            + " - the number of substitution pairs elements must be an even number";
            for (int i = 0; i < len; i += 2) {

                assert pairs[i] instanceof String
                        : astNode + " - first element of each pair must be a String: " + pairs[i];
                String hole = (String) pairs[i];
                assert hole.startsWith("%'") && hole.endsWith("'%")
                        : astNode
                                + " - first element of each pair must indicate a hole: "
                                + pairs[i];

                Object thing = pairs[i + 1];
                if (thing instanceof String
                        || thing instanceof String[]
                        || thing instanceof CodeToResolve) {
                    // String is for a small hole, and the String[] and CodeToResolve are for a big
                    // hole
                    this.substitutions.put(hole, thing);
                } else {
                    throw new RuntimeException(
                            hole + ": replacement is neither String, String[], nor CodeToResolve");
                }
            }
        }

        public void resolve(
                int indentLevel, List<String> codeLines, StringBuilder codeRangeMarkers) {

            assert !resolved : "already resolved";

            // Critical Condition:
            // The range (start and end line numbers) of code of an AST node resolved by this method
            // does not change
            // once this method is done for the AST node.

            boolean markCodeRange = plcsqlPos[0] > 0; // line > 0
            if (markCodeRange) {
                codeRangeMarkers.append(
                        String.format(
                                " (%d,%d,%d", codeLines.size() + 1, plcsqlPos[0], plcsqlPos[1]));
            }

            for (String line : template) {
                assert line.indexOf("\n") == -1
                        : "every line of a templates must be a single line: '" + line + "'";
                resolveTemplateLine(line, indentLevel, codeLines, codeRangeMarkers);
            }

            if (markCodeRange) {
                codeRangeMarkers.append(String.format(" )%d", codeLines.size() + 1));
            }

            resolved = true;
        }

        // -----------------------------------------------
        // Private
        // -----------------------------------------------

        private String substituteSmallHolesInLine(String line) {

            for (String hole : substitutions.keySet()) {
                if (!isBigHole(hole)) {
                    Object substitute = substitutions.get(hole);
                    if (substitute instanceof String) {
                        line = line.replace(hole, (String) substitute);
                    } else {
                        throw new RuntimeException(
                                String.format(
                                        "unreachable: non-string (%s) substitute for a small hole '%s'",
                                        substitute.getClass().getSimpleName(), hole));
                    }
                }
            }

            return line;
        }

        private void resolveTemplateLine(
                String line,
                int indentLevel,
                List<String> codeLines,
                StringBuilder codeRangeMarkers) {

            assert line != null;

            assert !line.endsWith(" ")
                    : "a template line may not have a trailing space: '" + line + "'";

            Set<String> smallHoles = new HashSet<>();
            String bigHole = getHoles(smallHoles, line);
            if (bigHole == null) {

                // case 1: word replacements in a single line (namely, small holes)

                if (smallHoles.size() > 0) {
                    line = substituteSmallHolesInLine(line);
                }
                if (line.trim().length() > 0) {
                    String indent = Misc.getIndent(indentLevel);
                    codeLines.add(indent + line);
                }
            } else {
                assert smallHoles.size() == 0;

                // case 2: expanded to multiple lines (namely, a single big hole)

                int spaces = line.indexOf(bigHole);
                int indentLevelDelta = spaces / Misc.INDENT_SIZE;
                String indent = Misc.getIndent(indentLevel + indentLevelDelta);

                String remainder = line.substring(spaces + bigHole.length());

                Object substitute = substitutions.get(bigHole);
                assert substitute != null : ("no substitute for a big hole " + bigHole);
                if (substitute instanceof String) {
                    String l = (String) substitute;
                    if (l.indexOf("%'") == -1) {
                        if (l.length() > 0) {
                            codeLines.add(indent + l);
                        }
                    } else {
                        resolveTemplateLine(
                                l, indentLevel + indentLevelDelta, codeLines, codeRangeMarkers);
                    }
                } else if (substitute instanceof String[]) {
                    for (String l : (String[]) substitute) {
                        if (l.indexOf("%'") == -1) {
                            if (l.length() > 0) {
                                codeLines.add(indent + l);
                            }
                        } else {
                            resolveTemplateLine(
                                    l, indentLevel + indentLevelDelta, codeLines, codeRangeMarkers);
                        }
                    }
                } else if (substitute instanceof CodeToResolve) {
                    int startLineIdx = codeLines.size();

                    ((CodeToResolve) substitute)
                            .resolve(indentLevel + indentLevelDelta, codeLines, codeRangeMarkers);

                    // Replace small holes, if any, returned from the subnodes.
                    // NOTE: Big holes do not exist in the code resolved by subnodes because the
                    // code templates are
                    //       written so. Otherwise, the code range of sub-subnodes, if any, should
                    // be altered.
                    int upper = codeLines.size();
                    for (int i = startLineIdx; i < upper; i++) {

                        String l = codeLines.get(i);
                        smallHoles.clear();
                        bigHole = getHoles(smallHoles, l);
                        assert bigHole == null
                                : "a line resolved by a subnode has a big hole: '" + l + "'";
                        // this condition is critical for the code range markers not to change once
                        // settled.
                        if (smallHoles.size() > 0) {
                            l = substituteSmallHolesInLine(l);
                            codeLines.set(i, l);
                        }
                    }

                } else {
                    throw new RuntimeException("unreachable: substitute=" + substitute);
                }

                // Append the remainder, if any, to the last line.
                // This is mainly for the commas after expressions.
                if (remainder.length() > 0) {
                    int lastLineIndex = codeLines.size() - 1;
                    String lastLine = codeLines.get(lastLineIndex);
                    codeLines.set(lastLineIndex, lastLine + remainder);
                }
            }
        }

        private static boolean isBigHole(String hole) {
            return hole.startsWith("%'+");
        }

        // collect small holes into 'holes' and return null.
        // Or return a big hole immediately if one found
        private static String getHoles(Set<String> holes, String line) {

            int i = 0;
            int len = line.length();
            boolean first = true;
            while (i < len) {
                int begin = line.indexOf("%'", i);
                if (begin == -1) {
                    return null; // no more holes
                }
                int end = line.indexOf("'%", begin + 2);
                if (end == -1) {
                    return null; // no more holes
                }

                if (end == begin + 2) {
                    // %''%
                    i = begin + 3;
                    continue; // not a hole
                }

                int j = begin + 2;
                if (line.charAt(j) == '+') {
                    // this is possible for a big hole
                    j++;
                }
                // Hole names can consist of dashes and capital letters
                for (; j < end; j++) {
                    char c = line.charAt(j);
                    if (c == '-' || (c >= 'A' && c <= 'Z')) {
                        // OK
                    } else {
                        break;
                    }
                }
                if (j < end) {
                    i = j;
                    continue; // not a hole
                }

                i = end + 2;

                String hole = line.substring(begin, i);
                if (first) {
                    first = false;
                    if (isBigHole(hole)) {
                        for (j = 0; j < begin; j++) {
                            assert line.charAt(j) == ' '
                                    : "only spaces allowed before a big hole: '" + line + "'";
                        }
                        assert line.indexOf("%'", i) == -1
                                : "no more holes after a big hole: '" + line + "'";

                        return hole;
                    }
                } else {
                    assert !isBigHole(hole)
                            : "big holes must be the only hole in the line: '" + hole + "'";
                }

                holes.add(hole);
            }

            return null;
        }
    }

    private List<String> getRecordFieldsDeclCode(List<Misc.Pair<String, Type>> selectList) {

        List<String> lines = new LinkedList<>();
        for (Misc.Pair<String, Type> f : selectList) {
            String tyJava = getJavaCodeOfType(f.e2);
            lines.add(String.format("  %1$s[] %2$s = new %1$s[1];", tyJava, f.e1));
        }

        return lines;
    }

    private List<String> getSetParamCode(List<Misc.Pair<String, Type>> selectList) {

        List<String> lines = new LinkedList<>();
        for (Misc.Pair<String, Type> f : selectList) {
            lines.add(f.e2.javaCode + " " + f.e1);
        }

        return lines;
    }

    private List<String> getRecordDeclCode(TypeRecord rec) {

        List<String> lines = new LinkedList<>();

        lines.add("private static class " + rec.javaCode + " {");

        List<String> fieldDecls = getRecordFieldsDeclCode(rec.selectList);
        lines.addAll(fieldDecls);

        // set method
        List<String> setParams = getSetParamCode(rec.selectList);
        lines.add(String.format("  %s set(%s) {", rec.javaCode, String.join(", ", setParams)));
        for (Misc.Pair<String, Type> f : rec.selectList) {
            lines.add(String.format("    this.%1$s[0] = %1$s;", f.e1));
        }
        lines.add(String.format("    return this;"));
        lines.add("  }");

        // setNull method
        lines.add(
                String.format(
                        "  %s setNull(Object dummy) {",
                        rec.javaCode)); // o: to take null expression
        for (Misc.Pair<String, Type> f : rec.selectList) {
            lines.add(String.format("    this.%s[0] = null;", f.e1));
        }
        lines.add(String.format("    return this;"));
        lines.add("  }");

        // copy method
        List<String> copyArgs = new LinkedList<>();
        for (Misc.Pair<String, Type> f : rec.selectList) {
            copyArgs.add(String.format("this.%s[0]", f.e1));
        }
        lines.add(String.format("  %s copy() {", rec.javaCode));
        lines.add(
                String.format(
                        "    return new %s().set(%s);", rec.javaCode, String.join(", ", copyArgs)));
        lines.add("  }");

        lines.add("}");

        if (rec.generateEq) {
            lines.add(
                    String.format(
                            "private static boolean opEq%1$s(%1$s l, %1$s r) {", rec.javaCode));
            int i = 0;
            for (Misc.Pair<String, Type> f : rec.selectList) {
                lines.add(
                        String.format(
                                "  %1$s Objects.equals(l.%2$s[0], r.%2$s[0])",
                                (i == 0 ? "return" : "  &&"), f.e1));
                i++;
            }
            lines.add("  ;");
            lines.add("}");
        }

        return lines;
    }

    // ------------------------------------------------------
    //

    private static String[] tmplLoopOptimizableVars =
            new String[] {
                "// declaring optimizable PreparedStatement variables",
                "%'+DECLARE-STATEMENTS'%",
                "try {",
                "  %'+MAIN-CODE'%",
                "} finally {",
                "  // closing optimized PreparedStatement objects",
                "  try {",
                "    %'+CLOSE-STATEMENTS'%",
                "  } catch (SQLException e) {",
                "    throw new SQL_ERROR(e.getMessage());",
                "  }",
                "}",
            };

    private CodeToResolve wrapWithStmtDeclareAndClose(
            Iterable<SqlUse> sqlUses, CodeToResolve code) {

        CodeTemplateList decls = new CodeTemplateList();
        CodeTemplateList closes = new CodeTemplateList();

        for (SqlUse u : sqlUses) {

            String klass = u.ofCallableStmt() ? "CallableStatement" : "PreparedStatement";

            String decl;
            if (u.usingRef()) {
                decl =
                        String.format(
                                "%1$s[] pstmtRef_%2$d = new %1$s[1];", klass, u.getSqlSerialNo());
            } else {
                decl = String.format("%s pstmt_%d = null;", klass, u.getSqlSerialNo());
            }
            decls.addElement(
                    new CodeTemplate("StatementDeclMoved", Misc.UNKNOWN_LINE_COLUMN, decl));

            String close;
            if (u.usingRef()) {
                close =
                        String.format(
                                "if (pstmtRef_%1$d[0] != null) { pstmtRef_%1$d[0].close(); }",
                                u.getSqlSerialNo());
            } else {
                close =
                        String.format(
                                "if (pstmt_%1$d != null) { pstmt_%1$d.close(); }",
                                u.getSqlSerialNo());
            }
            closes.addElement(
                    new CodeTemplate("StatementCloseMoved", Misc.UNKNOWN_LINE_COLUMN, close));
        }

        return new CodeTemplate(
                "loop optimizable PreparedStatement variables",
                Misc.UNKNOWN_LINE_COLUMN,
                tmplLoopOptimizableVars,
                "%'+DECLARE-STATEMENTS'%",
                decls,
                "%'+MAIN-CODE'%",
                code,
                "%'+CLOSE-STATEMENTS'%",
                closes);
    }

    private static CodeTemplate getEmptyCode() {
        return new CodeTemplate("empty code", Misc.UNKNOWN_LINE_COLUMN, "");
    }
}

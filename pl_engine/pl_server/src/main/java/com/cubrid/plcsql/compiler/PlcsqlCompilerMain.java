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

import com.cubrid.jsp.Server;
import com.cubrid.jsp.data.CompileRequest;
import com.cubrid.jsp.data.CompileResponse;
import com.cubrid.plcsql.compiler.antlrgen.PlcLexer;
import com.cubrid.plcsql.compiler.antlrgen.PlcParser;
import com.cubrid.plcsql.compiler.ast.Decl;
import com.cubrid.plcsql.compiler.ast.Unit;
import com.cubrid.plcsql.compiler.ast.UnitPkg;
import com.cubrid.plcsql.compiler.ast.UnitSp;
import com.cubrid.plcsql.compiler.error.SemanticError;
import com.cubrid.plcsql.compiler.error.SyntaxError;
import com.cubrid.plcsql.compiler.visitor.JavaCodeWriter;
import com.cubrid.plcsql.compiler.visitor.TypeChecker;
import java.io.File;
import java.io.FileNotFoundException;
import java.io.PrintStream;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import org.antlr.v4.runtime.*;
import org.antlr.v4.runtime.tree.*;

public class PlcsqlCompilerMain {

    public static class CodeAndPosition {

        public String code;
        public int row;
        public int col;

        CodeAndPosition(String code, int row, int col) {
            this.code = code;
            this.row = row;
            this.col = col;
        }

        @Override
        public String toString() {
            return String.format("(%d, %d) '%s'", row, col, code);
        }
    }

    // javaCode (out): the Java code translated from an SP or a package spec, for javac in the PL
    // server. It is not sent to the engine
    public static CompileResponse compilePLCSQL(
            CompileRequest request, Set<String> referencedClasses, StringBuilder javaCode) {

        int lineOffset = request.lineOffset;
        try {
            return compileInner(new InstanceStore(), request, referencedClasses, javaCode);
        } catch (SyntaxError e) {
            return compileError(e.line - lineOffset, e.column, e.getMessage(), lineOffset);
        } catch (SemanticError e) {
            return compileError(e.line - lineOffset, e.column, e.getMessage(), lineOffset);
        } catch (Throwable e) {
            Server.log(e);
            CompileResponse err = new CompileResponse(-1, 0, 0, "internal error");
            return err;
        }
    }

    // A line before the code of the user is reported as 0, which means no position.
    // Only the procedure of a trigger block has lines before the code. The engine reports its
    // error as one of the trigger, so the message carries the position as a run-time error does.
    private static CompileResponse compileError(int line, int column, String msg, int lineOffset) {
        if (line <= 0) {
            return new CompileResponse(-1, 0, 0, msg);
        }
        if (lineOffset > 0) {
            msg = String.format("\n  (line %d, column %d) %s", line, column, msg);
        }
        return new CompileResponse(-1, line, column, msg);
    }

    public static List<CodeAndPosition> checkSyntaxAndGetStaticSqls(String code) {

        CharStream input = CharStreams.fromString(code);
        PlcLexer lexer = new PlcLexer(input);

        SyntaxErrorIndicator lei = new SyntaxErrorIndicator(false);
        lexer.removeErrorListeners(); // This removes unwanted console output
        lexer.addErrorListener(lei);

        CommonTokenStream tokens = new CommonTokenStream(lexer);
        PlcParser parser = new PlcParser(tokens);

        SyntaxErrorIndicator sei = new SyntaxErrorIndicator(false);
        parser.removeErrorListeners(); // This removes unwanted console output
        parser.addErrorListener(sei);

        ParseTree ptree = parser.sql_script();

        StaticSqlCollector ssCollector = new StaticSqlCollector();
        ParseTreeWalker.DEFAULT.walk(ssCollector, ptree);

        return ssCollector.staticSqls;
    }

    // ------------------------------------------------------------------
    // Private
    // ------------------------------------------------------------------

    private static final String STR_EXPECTING = " expecting ";
    private static final int STR_EXPECTING_LEN = STR_EXPECTING.length();

    private static String cutExpectingClause(String errMsg) {

        int idx;
        if (errMsg != null && (idx = errMsg.lastIndexOf(STR_EXPECTING)) > 0) {

            String tail = errMsg.substring(idx + STR_EXPECTING_LEN);

            if (tail.matches("[A-Z0-9_]+") /* single token name */
                    || (tail.startsWith("'")
                            && tail.endsWith("'")) /* single token of the form '...' */
                    || (tail.startsWith("{")
                            && tail.endsWith("}") /* multiple tokens of the form {...} */)) {

                errMsg = errMsg.substring(0, idx);
            }
        }

        return errMsg;
    }

    private static ParseTree parse(CharStream input, boolean verbose, StringBuilder logStore) {

        long t0 = 0L;
        if (verbose) {
            t0 = System.currentTimeMillis();
        }

        PlcLexer lexer = new PlcLexer(input);

        SyntaxErrorIndicator lei = new SyntaxErrorIndicator(false);
        lexer.removeErrorListeners(); // This removes unwanted console output
        lexer.addErrorListener(lei);

        CommonTokenStream tokens = new CommonTokenStream(lexer);
        PlcParser parser = new PlcParser(tokens);

        SyntaxErrorIndicator sei = new SyntaxErrorIndicator(true);
        parser.removeErrorListeners(); // This removes unwanted console output
        parser.addErrorListener(sei);

        if (verbose) {
            t0 = logElapsedTime(logStore, "  preparing parser", t0);
        }

        ParseTree ret = parser.sql_script();

        if (verbose) {
            logElapsedTime(logStore, "  calling parser", t0);
        }

        return ret;
    }

    private static PrintStream getParseTreePrinterOutStream() {

        // create a output stream to print parse tree
        String outfile =
                Server.getServer().getRootPath().toString()
                        + File.separatorChar
                        + "log"
                        + File.separatorChar
                        + "PL-parse-tree.txt";
        File g = new File(outfile);
        try {
            return new PrintStream(g);
        } catch (FileNotFoundException e) {
            throw new RuntimeException(e);
        }
    }

    private static long logElapsedTime(StringBuilder logStore, String msg, long t0) {
        long t = System.currentTimeMillis();
        logStore.append(String.format("\n%7d : %s", (t - t0), msg));
        return t;
    }

    private static CompileResponse compileInner(
            InstanceStore iStore,
            CompileRequest request,
            Set<String> referencedClasses,
            StringBuilder javaCodeOut) {

        int type = request.type;
        String code = request.code;
        String bodyCode = request.bodyCode;
        String owner = request.owner;

        // System.out.println("[TEMP] text to the compiler");
        // System.out.println(code);

        assert (type == CompileRequest.PLCSQL_COMPILE_TYPE_SP
                        && !Misc.isEmptyStr(code)
                        && Misc.isEmptyStr(bodyCode))
                || (type == CompileRequest.PLCSQL_COMPILE_TYPE_PKG_SPEC && !Misc.isEmptyStr(code))
                || (type == CompileRequest.PLCSQL_COMPILE_TYPE_PKG_BODY
                        && Misc.isEmptyStr(code)
                        && !Misc.isEmptyStr(bodyCode));

        boolean verbose = request.mode.contains("v");
        boolean printParseTree = request.mode.contains("p");

        // With correlation names, the code is checked up to the type checking and is not
        // translated. The result has the fields of the names the code reads.
        int lineOffset = request.lineOffset;
        List<String> correlationNames = request.correlationNames;
        boolean checkOnly = !correlationNames.isEmpty();
        assert !checkOnly || type == CompileRequest.PLCSQL_COMPILE_TYPE_SP;

        long t0 = 0L;
        StringBuilder logStore = null;
        if (verbose) {
            t0 = System.currentTimeMillis();
            logStore = new StringBuilder();
        }

        // ------------------------------------------
        // parsing

        ParseTree codeTree = null, bodyCodeTree = null;

        if (type == CompileRequest.PLCSQL_COMPILE_TYPE_SP) {
            // for an SP

            CharStream input = CharStreams.fromString(code);
            codeTree = parse(input, verbose, logStore);
            if (codeTree == null) {
                throw new RuntimeException("parsing failed");
            }
        } else {
            // for a Package

            if (!Misc.isEmptyStr(bodyCode)) {
                CharStream input = CharStreams.fromString(bodyCode);
                bodyCodeTree = parse(input, verbose, logStore);
                if (bodyCodeTree == null) {
                    throw new RuntimeException("parsing failed for the package body code");
                }
            }

            if (Misc.isEmptyStr(code)) {
                assert type == CompileRequest.PLCSQL_COMPILE_TYPE_PKG_BODY;
                // just return:
                // semantic check and further processes are not possible without a spec code
                return new CompileResponse(type);
            } else {
                CharStream input = CharStreams.fromString(code);
                codeTree = parse(input, verbose, logStore);
                if (codeTree == null) {
                    throw new RuntimeException("parsing failed for the package spec code");
                }
            }
        }

        if (verbose) {
            t0 = logElapsedTime(logStore, "parsing", t0);
        }

        // ------------------------------------------
        // printing parse tree (optional)

        if (printParseTree) {

            // walk with a pretty printer to print parse tree
            PrintStream out = getParseTreePrinterOutStream();
            ParseTreePrinter pp = new ParseTreePrinter(out);

            if (type == CompileRequest.PLCSQL_COMPILE_TYPE_SP) {
                // for SP
                ParseTreeWalker.DEFAULT.walk(pp, codeTree);
            } else {
                // for Packages
                if (codeTree != null) {
                    ParseTreeWalker.DEFAULT.walk(pp, codeTree);
                }
                if (bodyCodeTree != null) {
                    ParseTreeWalker.DEFAULT.walk(pp, bodyCodeTree);
                }
            }

            out.close();

            if (verbose) {
                t0 = logElapsedTime(logStore, "parse tree printing", t0);
            }
        }

        // ------------------------------------------
        // converting parse tree to AST

        Unit unit;
        UnitSp unitSp = null;
        UnitPkg unitPkg = null;
        Set<String> referencedMethods = new HashSet<>();
        ParseTreeConverter converter =
                new ParseTreeConverter(
                        iStore,
                        owner,
                        referencedClasses,
                        referencedMethods,
                        lineOffset,
                        correlationNames);

        if (type == CompileRequest.PLCSQL_COMPILE_TYPE_SP) {
            unit = unitSp = (UnitSp) converter.visit(codeTree);
        } else {
            // either codeTree or bodyCodeTree can be null, but not both
            unit = unitPkg = converter.convertPackageCode(codeTree, bodyCodeTree);
        }

        if (verbose) {
            t0 = logElapsedTime(logStore, "converting to AST", t0);
        }

        // ------------------------------------------
        // typechecking

        TypeChecker typeChecker =
                new TypeChecker(iStore, converter.symbolStack, converter.dependencies, owner);
        typeChecker.visit(unit);

        if (verbose) {
            t0 = logElapsedTime(logStore, "typechecking", t0);
        }

        if (checkOnly) {
            if (verbose) {
                Server.log(unit.getClassName() + logStore.toString());
            }

            return new CompileResponse(converter.getCorrelationUses());
        }

        // ------------------------------------------
        // Java code generation

        // Slots of the unit's two per-invocation caches. The numbers are meaningful only within
        // this compilation: each field's size and every call site's index come from these maps.
        //
        //   authCheckedIndex - one slot per directly-referenced class, keyed by its class name.
        //                      Indexes authChecked, ownerName and targetClass, all of which are a
        //                      property of the class rather than of a single routine in it.
        //   methodIndex      - one slot per directly-referenced method, keyed by
        // "<class>.<method>".
        //                      Indexes method. A package class holds several routines, so this is
        //                      finer-grained than authCheckedIndex.
        Map<String, Integer> authCheckedIndex = new HashMap<>();
        int slot = 0;
        for (String cls : referencedClasses) {
            authCheckedIndex.put(cls, slot++);
        }

        Map<String, Integer> methodIndex = new HashMap<>();
        slot = 0;
        for (String mth : referencedMethods) {
            methodIndex.put(mth, slot++);
        }

        String javaCode =
                new JavaCodeWriter(
                                iStore,
                                authCheckedIndex,
                                methodIndex,
                                converter.unitOwner,
                                lineOffset)
                        .buildCodeLines(unit);

        if (verbose) {
            logElapsedTime(logStore, "Java code generation", t0);
        }

        // ------------------------------------------

        if (verbose) {
            Server.log(unit.getClassName() + logStore.toString());
        }

        javaCodeOut.append(javaCode);

        if (type == CompileRequest.PLCSQL_COMPILE_TYPE_SP) {

            return new CompileResponse(
                    CompileRequest.PLCSQL_COMPILE_TYPE_SP,
                    unitSp.getClassName(),
                    unitSp.getJavaSignature(),
                    unitSp.routine.sqlDataAccess,
                    typeChecker.dependencies);
        } else if (type == CompileRequest.PLCSQL_COMPILE_TYPE_PKG_SPEC) {

            CompileResponse resp =
                    new CompileResponse(
                            CompileRequest.PLCSQL_COMPILE_TYPE_PKG_SPEC,
                            unitPkg.getClassName(),
                            typeChecker.dependencies);

            assert converter.pkgSpecItems != null;
            for (Decl d : converter.pkgSpecItems.nodes) {
                d.addAsPkgItem(resp);
            }

            return resp;
        } else {
            assert false;
            return null;
        }
    }

    private static class SyntaxErrorIndicator extends BaseErrorListener {

        final boolean cutVariablePart;

        public SyntaxErrorIndicator(boolean cutVariablePart) {
            super();
            this.cutVariablePart = cutVariablePart;
        }

        @Override
        public void syntaxError(
                Recognizer<?, ?> recognizer,
                Object offendingSymbol,
                int line,
                int charPositionInLine,
                String msg,
                RecognitionException e) {

            // throw SyntaxError at the first syntax error
            String errMsg = cutVariablePart ? cutExpectingClause(msg) : msg;
            throw new SyntaxError(line, charPositionInLine + 1, errMsg);
        }
    }
}

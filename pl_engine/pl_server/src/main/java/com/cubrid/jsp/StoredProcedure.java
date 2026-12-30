/*
 * Copyright (C) 2008 Search Solution Corporation.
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

package com.cubrid.jsp;

import com.cubrid.jsp.code.Signature;
import com.cubrid.jsp.context.Context;
import com.cubrid.jsp.context.ContextManager;
import com.cubrid.jsp.data.DBType;
import com.cubrid.jsp.exception.ExecuteException;
import com.cubrid.jsp.exception.TypeMismatchException;
import com.cubrid.jsp.value.NullValue;
import com.cubrid.jsp.value.SetValue;
import com.cubrid.jsp.value.Value;
import com.cubrid.jsp.value.ValueUtilities;
import com.cubrid.plcsql.compiler.ast.Unit;
import cubrid.sql.CUBRIDOID;
import java.lang.reflect.Method;
import java.math.BigDecimal;
import java.sql.Date;
import java.sql.ResultSet;
import java.sql.Time;
import java.sql.Timestamp;
import java.util.Locale;

public class StoredProcedure {
    private String signature;
    private String authUser;
    private Value[] args;
    private int returnType;
    private int lang;

    private Class<?> targetClass;
    private TargetMethod target;

    private Object[] cachedResolved;

    // METHOD_TYPE in method_def.hpp
    private static final int LANG_JAVASP = 3;
    private static final int LANG_PLCSQL = 4;

    public StoredProcedure(
            String signature,
            String compileId,
            int lang,
            String authUser,
            Value[] args,
            int returnType)
            throws Exception {
        this.signature = signature;
        this.authUser = authUser;
        this.args = args;
        this.returnType = returnType;
        this.lang = lang;

        this.target = findTargetMethod(signature, compileId);

        this.cachedResolved = null;

        checkArgs();
    }

    private TargetMethod findTargetMethod(String signature, String compileId) throws Exception {

        Context ctx = ContextManager.getContextofCurrentThread();

        Signature sig = Signature.parse(signature);
        String mainClassName = sig.getClassName();

        Class<?> c = null;

        switch (lang) {
            case LANG_PLCSQL:
                // compileId is relevant only for LANG_PLCSQL
                assert compileId != null && compileId.length() > 0;
                c =
                        ctx.getCatalogClassLoaderRelay()
                                .findClassWithCompileId(mainClassName, compileId);
                if (ctx.isPkgInitByOtherThread(c)) {
                    // The package initialization calls the server, and this call through the
                    // server came back to the package. Waiting for the initialization to end
                    // would never end (see SpLib.checkExecuteAuthorization).
                    throw new ExecuteException(
                            "the package instance of "
                                    + getRoutineName(sig)
                                    + " is being initialized by a caller through the DB server");
                }
                break;

            case LANG_JAVASP:
                c = ctx.getFileClassLoader().loadClass(mainClassName);
                break;

            default:
                assert false;
                throw new ClassNotFoundException(sig.getClassName());
        }

        assert c != null;
        targetClass = c;
        TargetMethod target = new TargetMethod(sig);
        return target;
    }

    public Object[] getResolved() {
        if (args == null) {
            return null;
        }

        Object[] resolved = new Object[args.length];
        for (int i = 0; i < args.length; i++) {
            resolved[i] = args[i].getResolved();
        }

        return resolved;
    }

    private void checkArgs() throws TypeMismatchException {
        if (args == null) {
            return;
        }

        Class<?>[] argsTypes = target.getArgsTypes();
        if (argsTypes.length != args.length) {
            throw new TypeMismatchException(
                    "Argument count mismatch: expected "
                            + argsTypes.length
                            + ", but "
                            + args.length);
        }
        for (int i = 0; i < argsTypes.length; i++) {
            Object resolved;
            if (args[i] == null) {
                resolved = null;
            } else if (argsTypes[i] == byte.class || argsTypes[i] == Byte.class) {
                resolved = args[i].toByteObject();
            } else if (argsTypes[i] == short.class || argsTypes[i] == Short.class) {
                resolved = args[i].toShortObject();

            } else if (argsTypes[i] == int.class || argsTypes[i] == Integer.class) {
                resolved = args[i].toIntegerObject();

            } else if (argsTypes[i] == long.class || argsTypes[i] == Long.class) {
                resolved = args[i].toLongObject();

            } else if (argsTypes[i] == float.class || argsTypes[i] == Float.class) {
                resolved = args[i].toFloatObject();

            } else if (argsTypes[i] == double.class || argsTypes[i] == Double.class) {
                resolved = args[i].toDoubleObject();

            } else if (argsTypes[i] == String.class) {
                resolved = args[i].toString();

            } else if (argsTypes[i] == Date.class) {
                resolved = args[i].toDate();

            } else if (argsTypes[i] == Time.class) {
                resolved = args[i].toTime();

            } else if (argsTypes[i] == Timestamp.class) {
                if (args[i].getDbType() == DBType.DB_DATETIME) {
                    resolved = args[i].toDatetime();
                } else {
                    resolved = args[i].toTimestamp();
                }

            } else if (argsTypes[i] == BigDecimal.class) {
                resolved = args[i].toBigDecimal();

            } else if (argsTypes[i] == CUBRIDOID.class) {
                resolved = args[i].toOid();

            } else if (argsTypes[i] == Object.class) {
                resolved = args[i].toObject();

            } else if (argsTypes[i] == byte[].class) {
                resolved = args[i].toByteArray();

            } else if (argsTypes[i] == short[].class) {
                resolved = args[i].toShortArray();

            } else if (argsTypes[i] == int[].class) {
                resolved = args[i].toIntegerArray();

            } else if (argsTypes[i] == long[].class) {
                resolved = args[i].toLongArray();

            } else if (argsTypes[i] == float[].class) {
                resolved = args[i].toFloatArray();

            } else if (argsTypes[i] == double[].class) {
                resolved = args[i].toDoubleArray();

            } else if (argsTypes[i] == String[].class) {
                resolved = args[i].toStringArray();

            } else if (argsTypes[i] == Byte[].class) {
                resolved = args[i].toByteObjArray();

            } else if (argsTypes[i] == Short[].class) {
                resolved = args[i].toShortObjArray();

            } else if (argsTypes[i] == Integer[].class) {
                resolved = args[i].toIntegerObjArray();

            } else if (argsTypes[i] == Long[].class) {
                resolved = args[i].toLongObjArray();

            } else if (argsTypes[i] == Float[].class) {
                resolved = args[i].toFloatObjArray();

            } else if (argsTypes[i] == Double[].class) {
                resolved = args[i].toDoubleObjArray();

            } else if (argsTypes[i] == Date[].class) {
                resolved = args[i].toDateArray();

            } else if (argsTypes[i] == Time[].class) {
                resolved = args[i].toTimeArray();

            } else if (argsTypes[i] == Timestamp[].class) {
                if (args[i].getDbType() == DBType.DB_DATETIME) {
                    resolved = args[i].toDatetimeArray();
                } else {
                    resolved = args[i].toTimestampArray();
                }

            } else if (argsTypes[i] == BigDecimal[].class) {
                resolved = args[i].toBigDecimalArray();

            } else if (argsTypes[i] == CUBRIDOID[].class) {
                resolved = args[i].toOidArray();

            } else if (argsTypes[i] == ResultSet[].class) {
                resolved = args[i].toResultSetArray(null);

            } else if (argsTypes[i] == Object[].class) {
                resolved = args[i].toObjectArray();

            } else if (argsTypes[i] == byte[][].class) {
                resolved = args[i].toByteArrayArray();

            } else if (argsTypes[i] == short[][].class) {
                resolved = args[i].toShortArrayArray();

            } else if (argsTypes[i] == int[][].class) {
                resolved = args[i].toIntegerArrayArray();

            } else if (argsTypes[i] == long[][].class) {
                resolved = args[i].toLongArrayArray();

            } else if (argsTypes[i] == float[][].class) {
                resolved = args[i].toFloatArrayArray();

            } else if (argsTypes[i] == double[].class) {
                resolved = args[i].toDoubleArrayArray();

            } else if (argsTypes[i] == String[][].class) {
                resolved = args[i].toStringArrayArray();

            } else if (argsTypes[i] == Byte[][].class) {
                resolved = args[i].toByteObjArrayArray();

            } else if (argsTypes[i] == Short[][].class) {
                resolved = args[i].toShortObjArrayArray();

            } else if (argsTypes[i] == Integer[][].class) {
                resolved = args[i].toIntegerObjArrayArray();

            } else if (argsTypes[i] == Long[][].class) {
                resolved = args[i].toLongObjArrayArray();

            } else if (argsTypes[i] == Float[][].class) {
                resolved = args[i].toFloatObjArrayArray();

            } else if (argsTypes[i] == Double[][].class) {
                resolved = args[i].toDoubleObjArrayArray();

            } else if (argsTypes[i] == Date[][].class) {
                resolved = args[i].toDateArrayArray();

            } else if (argsTypes[i] == Time[][].class) {
                resolved = args[i].toTimeArrayArray();

            } else if (argsTypes[i] == Timestamp[][].class) {
                if (args[i].getDbType() == DBType.DB_DATETIME) {
                    resolved = args[i].toDatetimeArrayArray();
                } else {
                    resolved = args[i].toTimestampArrayArray();
                }

            } else if (argsTypes[i] == BigDecimal[][].class) {
                resolved = args[i].toBigDecimalArrayArray();

            } else if (argsTypes[i] == CUBRIDOID[][].class) {
                resolved = args[i].toOidArrayArray();

            } else if (argsTypes[i] == ResultSet[][].class) {
                resolved = args[i].toResultSetArrayArray(null);

            } else if (argsTypes[i] == Object[][].class) {
                resolved = args[i].toObjectArrayArray();

            } else {
                throw new TypeMismatchException(
                        "Not supported data type: '" + argsTypes[i].getName() + "'");
            }

            args[i].setResolved(resolved);
        }
    }

    public Value invoke() throws Exception {
        Method m = target.getMethod(targetClass);
        if (cachedResolved == null) {
            cachedResolved = getResolved();
        }
        Object result;
        try {
            result = m.invoke(null, cachedResolved);
        } catch (ExceptionInInitializerError e) {
            if (lang != LANG_PLCSQL) {
                throw e;
            }
            // the first call of a package whose initialization fails (as SpLib.invokeMethod): the
            // next call initializes it again
            Server.log(e);
            ContextManager.getContextofCurrentThread()
                    .getCatalogClassLoaderRelay()
                    .discardClassOfFailedInit(targetClass);
            String routine = getRoutineName(Signature.parse(signature));
            Throwable cause = e.getCause();
            if (cause == null) {
                // unlikely
                throw new ExecuteException(
                        "error while initializing the package instance of " + routine);
            } else {
                throw new ExecuteException(
                        "error while initializing the package instance of "
                                + routine
                                + ": "
                                + cause.getMessage());
            }
        } catch (NoClassDefFoundError e) {
            if (lang != LANG_PLCSQL) {
                throw e;
            }
            // a class whose initialization failed once is not initialized again (as
            // SpLib.invokeMethod). The message of e has the name of the class. It comes when
            // another thread took the class before its class loader was left out: the next call
            // initializes it again.
            Server.log(e);
            ContextManager.getContextofCurrentThread()
                    .getCatalogClassLoaderRelay()
                    .discardClassOfFailedInit(targetClass);
            throw new ExecuteException(
                    "Could not initialize the executable of "
                            + Unit.decodeClassName(targetClass.getName())
                            + ": its initialization failed earlier in this session");
        }
        return ValueUtilities.createValueFrom(result);
    }

    // <owner>.<package>.<routine> of a package routine, in lowercase as the server prints it
    private static String getRoutineName(Signature sig) {
        return Unit.decodeClassName(sig.getClassName())
                + "."
                + sig.getMethodName().toLowerCase(Locale.ROOT);
    }

    public Value makeOutValue(int idx) throws TypeMismatchException, ExecuteException {
        Class<?>[] argsTypes = target.getArgsTypes();
        if (argsTypes[idx].isArray()) {
            Value resolved = ValueUtilities.createValueFrom(cachedResolved[idx]);
            if (resolved instanceof SetValue) {
                return ((SetValue) resolved).toValueArray()[0];
            } else {
                return resolved;
            }
        } else {
            return new NullValue();
        }
    }

    public int getReturnType() {
        return returnType;
    }

    public Value[] getArgs() {
        return args;
    }

    public void setArgs(Value[] args) {
        this.args = args;
    }

    public String getSignature() {
        return signature;
    }

    public TargetMethod getTarget() {
        return target;
    }

    public String getAuthUser() {
        return authUser;
    }
}

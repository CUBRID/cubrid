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

import com.cubrid.jsp.data.DBType;
import com.cubrid.jsp.value.NumericValue;
import com.cubrid.plcsql.compiler.type.Type;
import com.cubrid.plcsql.compiler.type.TypeChar;
import com.cubrid.plcsql.compiler.type.TypeNumeric;
import com.cubrid.plcsql.compiler.type.TypeVarchar;

public class DBTypeAdapter {

    // block_type_is_supported () in trigger_manager.c follows this list. Change them together.
    public static boolean isSupported(int dbType) {
        switch (dbType) {
            case DBType.DB_NULL:
            case DBType.DB_CHAR:
            case DBType.DB_STRING:
            case DBType.DB_SHORT:
            case DBType.DB_INT:
            case DBType.DB_BIGINT:
            case DBType.DB_NUMERIC:
            case DBType.DB_FLOAT:
            case DBType.DB_DOUBLE:
            case DBType.DB_DATE:
            case DBType.DB_TIME:
            case DBType.DB_DATETIME:
            case DBType.DB_TIMESTAMP:
                return true;
        }

        return false;
    }

    public static Type getDeclType(InstanceStore iStore, int dbType, int prec, short scale) {
        return getType(iStore, dbType, true, prec, scale);
    }

    public static Type getValueType(InstanceStore iStore, int dbType) {
        return getType(iStore, dbType, false, -1, (short) -1); // ignore precision and scale
    }

    // type code of a package variable or constant stored in the catalog.
    // PL-only types, which do not have their DB types, get special codes.
    public static int getPkgVarDbType(Type ty) {
        switch (ty.idx) {
            case Type.IDX_BOOLEAN:
                return DBType.DB_PL_BOOLEAN;
            case Type.IDX_SYS_REFCURSOR:
                return DBType.DB_PL_SYS_REFCURSOR;
            case Type.IDX_RECORD:
                return DBType.DB_PL_RECORD;
            default:
                return ty.dbType;
        }
    }

    public static String getSqlTypeName(int dbType) {

        switch (dbType) { // got from com.cubrid.jsp.data.DBType
            case DBType.DB_NULL:
                return "NULL";
            case DBType.DB_INT:
                return "INT";
            case DBType.DB_FLOAT:
                return "FLOAT";
            case DBType.DB_DOUBLE:
                return "DOUBLE";
            case DBType.DB_STRING:
                return "STRING";
            case DBType.DB_OBJECT:
                return "OBJECT";
            case DBType.DB_SET:
                return "SET";
            case DBType.DB_MULTISET:
                return "MULTISET";
            case DBType.DB_SEQUENCE:
                return "SEQUENCE";
            case DBType.DB_TIME:
                return "TIME";
            case DBType.DB_TIMESTAMP:
                return "TIMESTAMP";
            case DBType.DB_DATE:
                return "DATE";
            case DBType.DB_MONETARY:
                return "MONETARY";
            case DBType.DB_SHORT:
                return "SHORT";
            case DBType.DB_NUMERIC:
                return "NUMERIC";
            case DBType.DB_OID:
                return "OID";
            case DBType.DB_CHAR:
                return "CHAR";
            case DBType.DB_RESULTSET:
                return "RESULTSET";
            case DBType.DB_BIGINT:
                return "BIGINT";
            case DBType.DB_DATETIME:
                return "DATETIME";
            case DBType.DB_BIT:
                return "BIT";
            case DBType.DB_VARBIT:
                return "VARBIT";
            case DBType.DB_BLOB:
                return "BLOB";
            case DBType.DB_CLOB:
                return "CLOB";
            case DBType.DB_ENUMERATION:
                return "ENUMERATION";
            case DBType.DB_TIMESTAMPTZ:
                return "TIMESTAMPTZ";
            case DBType.DB_TIMESTAMPLTZ:
                return "TIMESTAMPLTZ";
            case DBType.DB_DATETIMETZ:
                return "DATETIMETZ";
            case DBType.DB_DATETIMELTZ:
                return "DATETIMELTZ";
            case DBType.DB_JSON:
                return "JSON";
            case DBType.DB_BFILE:
                return "BFILE";
            case DBType.DB_CFILE:
                return "CFILE";
            default:
                return "UNKNOWN (code " + dbType + ")";
        }
    }

    // ---------------------------------------------------------
    // Private
    // ---------------------------------------------------------

    private static Type getType(
            InstanceStore iStore, int dbType, boolean includePrecision, int prec, short scale) {
        switch (dbType) {
            case DBType.DB_NULL:
                return Type.NULL;
            case DBType.DB_CHAR:
                if (includePrecision) {
                    if (prec == -1) {
                        prec = TypeChar.DEFAULT_LEN;
                    }
                    assert prec >= 1 && prec <= TypeChar.MAX_LEN : ("invalid precision " + prec);
                    return TypeChar.getInstance(iStore, prec);
                } else {
                    return Type.STRING_ANY;
                }
            case DBType.DB_STRING:
                if (includePrecision) {
                    if (prec == -1) {
                        prec = TypeVarchar.DEFAULT_LEN;
                    } else if (prec == 0) { // 0 for STRING (by test)
                        prec = TypeVarchar.MAX_LEN;
                    }
                    assert prec >= 1 && prec <= TypeVarchar.MAX_LEN : ("invalid precision " + prec);
                    return TypeVarchar.getInstance(iStore, prec);
                } else {
                    return Type.STRING_ANY;
                }
            case DBType.DB_SHORT:
                return Type.SHORT;
            case DBType.DB_INT:
                return Type.INT;
            case DBType.DB_BIGINT:
                return Type.BIGINT;
            case DBType.DB_NUMERIC:
                if (includePrecision) {
                    assert prec >= NumericValue.DB_MIN_NUMERIC_PRECISION
                                    && prec <= NumericValue.DB_MAX_NUMERIC_PRECISION
                            : ("invalid precision " + prec);
                    assert scale >= NumericValue.DB_MIN_NUMERIC_SCALE
                                    && scale <= NumericValue.DB_MAX_NUMERIC_SCALE
                            : ("invalid scale " + scale + " (with precision " + prec + ")");
                    return TypeNumeric.getInstance(iStore, prec, scale);
                } else {
                    return Type.NUMERIC_ANY;
                }
            case DBType.DB_FLOAT:
                return Type.FLOAT;
            case DBType.DB_DOUBLE:
                return Type.DOUBLE;
            case DBType.DB_DATE:
                return Type.DATE;
            case DBType.DB_TIME:
                return Type.TIME;
            case DBType.DB_DATETIME:
                return Type.DATETIME;
            case DBType.DB_TIMESTAMP:
                return Type.TIMESTAMP;
            default:
                assert false : "unreachable";
                throw new RuntimeException("unreachable");
        }
    }
}

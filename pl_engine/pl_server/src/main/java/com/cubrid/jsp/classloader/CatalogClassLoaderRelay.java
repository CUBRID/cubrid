/*
 *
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

package com.cubrid.jsp.classloader;

import java.util.HashMap;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;

public class CatalogClassLoaderRelay extends ClassLoader {

    public CatalogClassLoaderRelay() {
        super(getSystemClassLoader());
    }

    @Override
    public Class<?> loadClass(String name) throws ClassNotFoundException {

        // Every call of a stored procedure comes here for its main class. super.loadClass() takes
        // the lock of this class loader and asks the parent first, which searches the class path
        // and fails, every time: this class loader defines no class, so findLoadedClass() never
        // finds one. The main classes already loaded are kept here and found without the lock.
        String unitKey = getInvariantPartOfMainClassName(name);
        if (unitKey != null) {
            Class<?> loaded = loadedMainClasses.get(unitKey);
            if (loaded != null && loaded.getName().equals(name)) {
                return loaded;
            }
        }

        // CatalogClassLoaderRelay cannot be an initiating class loader of the class of the given
        // name because
        //   . it does not call defineClass(), and
        //   . JVM does not call loadClass on it, but only the application code does.
        // This overriding is only to check the assertion. TODO: remove this overriding after some
        // time.

        assert findLoadedClass(name) == null
                : "CatalogClassLoaderRelay may not be an initiating class loader for " + name;
        Class<?> ret = super.loadClass(name);
        if (unitKey != null) {
            // a unit recompiled to a new class replaces its old one, as in unitClassLoaders
            loadedMainClasses.put(unitKey, ret);
        }
        return ret;
    }

    @Override
    public Class<?> findClass(String mainClassName) throws ClassNotFoundException {

        // The argument mainClassName must be always the name of a main class of an SP because
        // the only reaching path to this method is from StoredProcedure::findTargetMethod.
        // Especially, delegation from a CatalogClassLoader does not reach here because classloading
        // of a main class's nested class is done within the CatalogClassLoader (see
        // CatalogClassLoader::loadClass)

        // main class name ends with a string of the form _<seqno>_<creation-time>
        // Detaching this string yields the invariant part of the main class name
        // (invariant over recreations by executing CREATE OR REPLACE PROCEDURE/FUNCTION)
        // of the form Proc_<owner-name-len>_<owner-name>_<procedure-name> or
        // Func_<owner-name-len>_<owner-name>_<function-name>.
        String unitKey = getInvariantPartOfMainClassName(mainClassName);
        if (unitKey == null) {
            // the name is not a unit (procedure, function) class name
            throw new ClassNotFoundException(mainClassName);
        }

        CatalogClassLoader classLoader = unitClassLoaders.get(unitKey);
        if (classLoader == null || !mainClassName.equals(classLoader.mainClassName)) {
            // if the unit's class is first loaded or it is recompiled to a new class
            classLoader = new CatalogClassLoader(mainClassName, this);
            unitClassLoaders.put(unitKey, classLoader);
        }

        assert classLoader != null;

        // CAUTION: do not use classLoader.loadClass() :
        //  it will result in an infinite loop because classLoader's parent is this relaying class
        return classLoader.findClass(mainClassName);
    }

    public void clear() {
        unitClassLoaders.clear();
        loadedMainClasses.clear();
    }

    // =======================
    // Private
    // =======================

    private Map<String, CatalogClassLoader> unitClassLoaders = new HashMap<>();

    // main classes loaded through this class loader, by the invariant part of their names
    private final Map<String, Class<?>> loadedMainClasses = new ConcurrentHashMap<>();

    private static String getInvariantPartOfMainClassName(String mainClassName) {

        // mainClassName should be of the form <invariant-part>_<seqno>_<creation-time>
        // where <invariant-part> starts with 'Proc_' or 'Func_'.

        if (!mainClassName.startsWith("Proc_") && !mainClassName.startsWith("Func_")) {
            return null;
        }

        int lastIndex = mainClassName.lastIndexOf('_');
        if (lastIndex == -1) {
            return null;
        }

        lastIndex = mainClassName.lastIndexOf('_', lastIndex - 1);
        if (lastIndex == -1) {
            return null;
        }

        return mainClassName.substring(0, lastIndex);
    }
}

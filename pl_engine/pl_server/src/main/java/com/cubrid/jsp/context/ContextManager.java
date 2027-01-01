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

package com.cubrid.jsp.context;

import com.cubrid.jsp.ExecuteThread;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.ConcurrentMap;

public class ContextManager {

    // singleton
    private ContextManager() {
        //
    }

    // Context ID => Context Object
    private static ConcurrentMap<Long, Context> contextMap = new ConcurrentHashMap<Long, Context>();

    public static Context getContext(long id) {
        return contextMap.computeIfAbsent(
                id,
                k -> {
                    // System.out.println ("new session =" + id); // for debug
                    return new Context(k);
                });
    }

    // The server raises the generation of a session when it interrupts a call of the session. A
    // context of an older generation is replaced here, atomically, so that the requests of one
    // generation that arrive together on several connections get one new context. A request of an
    // older generation uses the current context.
    public static Context getContext(long id, long generation) {
        Context cur = contextMap.get(id);
        if (cur != null && cur.getGeneration() >= generation) {
            return cur;
        }

        Context[] replaced = new Context[1];
        Context ctx =
                contextMap.compute(
                        id,
                        (k, old) -> {
                            if (old == null) {
                                return new Context(k, generation);
                            }
                            if (old.getGeneration() < generation) {
                                replaced[0] = old;
                                return new Context(k, generation);
                            }
                            return old;
                        });

        // an interrupted call may still be using it: the new context shares nothing with it
        if (replaced[0] != null) {
            replaced[0].destroy();
        }
        return ctx;
    }

    public static void destroyContext(long id) {
        Context ctx = contextMap.remove(id);
        if (ctx != null) {
            // System.out.println ("deleted session =" + id); // for debug
            ctx.destroy();
        }
    }

    public static Context getContextofCurrentThread() {
        Thread t = Thread.currentThread();
        if (t instanceof ExecuteThread) {
            Context ret = ((ExecuteThread) t).getCurrentContext();
            if (ret == null) {
                throw new IllegalStateException("PL context of the current thread is null");
            }
            return ret;
        } else {
            throw new IllegalStateException(
                    "PL context was accessed from a non-managed thread "
                            + t.getClass().getName()
                            + " (name=\""
                            + t.getName()
                            + "\", id="
                            + t.getId()
                            + ")");
        }
    }
}

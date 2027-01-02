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

package com.cubrid.jsp.context;

import static org.junit.jupiter.api.Assertions.*;

import java.util.Set;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import org.junit.jupiter.api.Test;

public class TestContextManager {

    @Test
    public void sameGenerationKeepsTheContext() {
        long id = 1001;
        Context c0 = ContextManager.getContext(id, 0);
        assertSame(c0, ContextManager.getContext(id, 0));
        assertSame(c0, ContextManager.getContext(id));
        ContextManager.destroyContext(id);
    }

    @Test
    public void newerGenerationReplacesAndOlderDoesNot() {
        long id = 1002;
        Context c0 = ContextManager.getContext(id, 0);
        Context c2 = ContextManager.getContext(id, 2);
        assertNotSame(c0, c2);
        assertEquals(2, c2.getGeneration());
        // a request sent before the interrupt uses the current context
        assertSame(c2, ContextManager.getContext(id, 1));
        assertSame(c2, ContextManager.getContext(id, 2));
        ContextManager.destroyContext(id);
    }

    @Test
    public void concurrentRequestsOfOneGenerationGetOneContext() throws Exception {
        long id = 1003;
        ContextManager.getContext(id, 0);
        int n = 16;
        Set<Context> seen = ConcurrentHashMap.newKeySet();
        CountDownLatch start = new CountDownLatch(1);
        Thread[] threads = new Thread[n];
        for (int i = 0; i < n; i++) {
            threads[i] =
                    new Thread(
                            () -> {
                                try {
                                    start.await();
                                } catch (InterruptedException e) {
                                    return;
                                }
                                seen.add(ContextManager.getContext(id, 1));
                            });
            threads[i].start();
        }
        start.countDown();
        for (Thread t : threads) {
            t.join();
        }
        assertEquals(1, seen.size());
        assertEquals(1, seen.iterator().next().getGeneration());
        ContextManager.destroyContext(id);
    }
}

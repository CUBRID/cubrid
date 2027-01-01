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

import com.cubrid.jsp.code.CompiledCode;
import com.cubrid.jsp.code.CompiledCodeSet;
import com.cubrid.jsp.code.SourceCode;
import com.cubrid.jsp.compiler.MemoryJavaCompiler;
import com.cubrid.jsp.context.Context;
import com.cubrid.jsp.context.ContextManager;
import com.cubrid.jsp.data.CUBRIDPacker;
import com.cubrid.jsp.data.CUBRIDUnpacker;
import com.cubrid.jsp.data.CompileRequest;
import com.cubrid.jsp.data.CompileResponse;
import com.cubrid.jsp.data.DataUtilities;
import com.cubrid.jsp.exception.ExecuteException;
import com.cubrid.jsp.exception.TypeMismatchException;
import com.cubrid.jsp.protocol.BootstrapRequest;
import com.cubrid.jsp.protocol.Header;
import com.cubrid.jsp.protocol.PrepareArgs;
import com.cubrid.jsp.protocol.RequestCode;
import com.cubrid.jsp.value.Value;
import com.cubrid.plcsql.compiler.PlcsqlCompilerMain;
import com.cubrid.plcsql.predefined.PlcsqlRuntimeError;
import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.ByteArrayOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.lang.reflect.InvocationTargetException;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.sql.SQLException;
import java.util.ArrayList;
import java.util.Base64;
import java.util.HashSet;
import java.util.List;
import java.util.Set;
import java.util.concurrent.LinkedBlockingQueue;
import org.apache.commons.compress.archivers.jar.JarArchiveEntry;
import org.apache.commons.compress.archivers.jar.JarArchiveOutputStream;

public class ExecuteThread extends Thread {
    private Socket client;

    private DataInputStream input;
    private DataOutputStream output;

    /*
     * TODO: It will be replaced with DirectByteBuffer-based new buffer which
     * dynamically extended if overflow exists
     */
    /*
     * Since DirectByteBuffer's allocation time is slow, DirectByteBuffer pooling
     * should be implemented
     */
    private ByteBuffer resultBuffer;

    private CUBRIDUnpacker unpacker = new CUBRIDUnpacker();
    private CUBRIDPacker packer;

    /*
     * Hand-off of the request payload from listenCommand() to the process*() method that consumes
     * it - both run on this thread, reading this thread's socket. It used to live on the session
     * Context, which is shared: with a session executing on several ExecuteThreads at once (one
     * per px worker running a stored procedure), the threads stole each other's payloads. The
     * callback responses are read straight off the own socket (receiveBuffer()), so nothing else
     * ever needed the queue to be shared.
     */
    private final LinkedBlockingQueue<ByteBuffer> inBound = new LinkedBlockingQueue<ByteBuffer>();

    /*
     * Whether the current invocation must not use the server-side default connection. Set from
     * the invoke payload on every invocation: true only for a PARALLEL_ENABLE routine.
     * Keep it per thread because the Context is shared by the session's execution threads; an
     * undeclared routine on the leader and a routine on a px worker can carry different values.
     */
    private boolean serverSideSqlForbidden = false;

    /*
     * True from right before a request to the server is sent until its whole response is read.
     * An error such as StackOverflowError can end the exchange half-way, leaving the rest of the
     * request unsent or the response in the socket; then the connection is out of step and must
     * not be used any more. Nothing runs on the error path to keep it true, so it works for any
     * error. requestToServer () and writeReply () refuse to use such a connection, and run ()
     * closes it.
     */
    private boolean exchangePending = false;

    /*
     * Query handlers of the statements closed since the last prepare of this thread. The next
     * prepare carries them, so that releasing them takes no round trip of its own. Keep them per
     * thread: a nested call through the server has another thread and another handler list in
     * cub_server.
     */
    private final List<Integer> closedHandlers = new ArrayList<>();

    public List<Integer> getClosedHandlers() {
        return closedHandlers;
    }

    public static void addClosedHandlerOnCurrentThread(int handlerId) {
        Thread current = Thread.currentThread();
        if (current instanceof ExecuteThread) {
            ((ExecuteThread) current).closedHandlers.add(handlerId);
        }
    }

    public boolean isServerSideSqlForbidden() {
        return serverSideSqlForbidden;
    }

    /* true when the calling thread's invocation is forbidden from using server-side SQL */
    public static boolean isServerSideSqlForbiddenOnCurrentThread() {
        Thread current = Thread.currentThread();
        return current instanceof ExecuteThread
                && ((ExecuteThread) current).isServerSideSqlForbidden();
    }

    private StoredProcedure storedProcedure = null;
    private PrepareArgs prepareArgs = null;

    private Context ctx = null;

    ExecuteThread(Socket client) throws IOException {
        super();
        this.client = client;
        output = new DataOutputStream(new BufferedOutputStream(this.client.getOutputStream()));

        resultBuffer = ByteBuffer.allocate(4096);

        packer = new CUBRIDPacker(resultBuffer);
    }

    public Socket getSocket() {
        return client;
    }

    public Context getCurrentContext() {
        return ctx;
    }

    public void closeSocket() {
        try {
            output.close();
            client.close();
        } catch (IOException e) {
        }

        client = null;
        output = null;
    }

    @Override
    public void run() {
        /* main routine handling stored procedure */
        Header header = null;
        try {
            while (true) {
                try {
                    header = listenCommand();
                    switch (header.code) {
                            /*
                             * the following two request codes are for processing java stored procedure
                             * routine
                             */
                        case RequestCode.INVOKE_SP:
                            {
                                processStoredProcedure();
                                break;
                            }

                        case RequestCode.COMPILE:
                            {
                                processCompile();
                                break;
                            }

                        case RequestCode.DESTROY:
                            {
                                ContextManager.destroyContext(ctx.getSessionId());
                                break;
                            }

                            /* the following request codes are for system requests */
                        case RequestCode.UTIL_BOOTSTRAP:
                            {
                                processBootstrap();
                                break;
                            }
                        case RequestCode.UTIL_PING:
                            {
                                String ping = Server.getServer().getServerName();

                                resultBuffer.clear(); /* prepare to put */
                                packer.setBuffer(resultBuffer);
                                packer.packString(ping);

                                resultBuffer = packer.getBuffer();
                                writeReply(resultBuffer);
                                break;
                            }
                        case RequestCode.UTIL_STATUS:
                            {
                                // TODO: create a packable class for status
                                resultBuffer.clear(); /* prepare to put */
                                packer.setBuffer(resultBuffer);

                                packer.packInt(Server.getServer().getServerPort());
                                packer.packString(Server.getServer().getServerName());
                                List<String> vm_args = Server.getJVMArguments();
                                packer.packInt(vm_args.size());
                                for (String arg : vm_args) {
                                    packer.packString(arg);
                                }

                                resultBuffer = packer.getBuffer();
                                writeReply(resultBuffer);
                                break;
                            }

                            /* invalid request */
                        default:
                            {
                                // throw new ExecuteException ("invalid request code: " +
                                // requestCode);
                            }
                    }
                } catch (Throwable e) {
                    if (e instanceof IOException) {
                        /*
                         * CAS disconnects socket
                         * 1) end of the procedure successfully by calling jsp_close_internal_connection
                         * 2) socket is in invalid status. we do not have to deal with it here.
                         */
                        break;
                    } else {
                        Throwable throwable = e;
                        if (e instanceof InvocationTargetException) {
                            throwable = ((InvocationTargetException) e).getTargetException();
                        } else if (e instanceof ExceptionInInitializerError) {
                            throwable = ((ExceptionInInitializerError) e).getCause();
                        }
                        Server.log(throwable);
                        try {
                            // TODO: error managing module
                            if (throwable instanceof SQLException) {
                                String msg = throwable.getMessage();
                                if (msg == null) {
                                    msg = "Unexpected sql error";
                                }
                                sendError(msg);
                            } else if (throwable instanceof PlcsqlRuntimeError) {
                                PlcsqlRuntimeError plcsqlError = (PlcsqlRuntimeError) throwable;
                                int line = plcsqlError.getLine();
                                int col = plcsqlError.getColumn();
                                String errMsg = plcsqlError.getMessage();

                                errMsg =
                                        PlcsqlRuntimeError.prependLocationToErrMsg(
                                                line, col, errMsg);
                                sendError(errMsg);
                            } else {
                                String msg = throwable.getMessage();
                                if (msg == null) {
                                    msg = "Unexpected internal error";
                                }
                                sendError(msg);
                            }
                        } catch (IOException e1) {
                            Server.log(e1);
                        }
                    }
                } finally {
                    ctx = null;
                    // its target class may hold the Context of the session in a static field (the
                    // connection of the generated code): do not keep it after the session has ended
                    storedProcedure = null;
                }

                if (exchangePending) {
                    // the server reads the end of the connection as the end of the request
                    break;
                }
            }
        } finally {
            closeSocket();
        }
    }

    private Header listenCommand() throws Exception {
        /* per-invocation state; makeStoredProcedure () sets the forbidden flag from the payload */
        serverSideSqlForbidden = false;
        closedHandlers.clear();

        ByteBuffer inputBuffer = receiveBuffer();

        /* an earlier routine, or a thread it started, may have set the interrupt status */
        Thread.interrupted();

        unpacker.setBuffer(inputBuffer);

        /* read header */
        Header header = new Header(unpacker);
        if (header.code == RequestCode.INVOKE_SP || header.code == RequestCode.COMPILE) {
            // the server sends the generation of the session's context first in these requests
            long generation = unpacker.unpackBigint();
            ctx = ContextManager.getContext(header.sessionId, generation);
        } else {
            ctx = ContextManager.getContext(header.sessionId);
        }

        int startOffset = unpacker.getCurrentPosition();
        int payloadSize = unpacker.getCurrentLimit() - startOffset;
        if (payloadSize > 0) {
            ByteBuffer payloadBuffer =
                    ByteBuffer.wrap(inputBuffer.array(), startOffset, payloadSize);

            inBound.add(payloadBuffer);
        }

        return header;
    }

    private ByteBuffer receiveBuffer() throws IOException {
        if (input == null) {
            input = new DataInputStream(new BufferedInputStream(this.client.getInputStream()));
        }

        int size = input.readInt(); // size
        byte[] bytes = new byte[size];
        input.readFully(bytes);

        return ByteBuffer.wrap(bytes);
    }

    private void writeBuffer(ByteBuffer buffer) throws IOException {
        output.writeInt(buffer.position());
        output.write(buffer.array(), 0, buffer.position());
        output.flush();
    }

    private void checkInStep() throws IOException {
        if (exchangePending) {
            throw new IOException(
                    "the connection to the server is out of step: an earlier request to the server"
                            + " did not get its whole response");
        }
    }

    // a request to the server during a request of the server: sends it and returns its response
    public ByteBuffer requestToServer(int code, ByteBuffer buffer) throws IOException {
        checkInStep();
        exchangePending = true;
        writeBuffer(packCommand(code, buffer));
        ByteBuffer response = receiveBuffer();
        exchangePending = false;
        return response;
    }

    // a request to the server whose request code is in the payload
    public ByteBuffer requestToServer(ByteBuffer buffer) throws IOException {
        return requestToServer(RequestCode.INTERNAL_JDBC, buffer);
    }

    // the reply that ends a request of the server
    private void writeReply(ByteBuffer buffer) throws IOException {
        checkInStep();
        writeBuffer(buffer);
    }

    public CUBRIDUnpacker getUnpacker() {
        return unpacker;
    }

    private void readSessionParameter(CUBRIDUnpacker unpacker) {
        int paramCnt = (int) unpacker.unpackBigint();
        if (paramCnt > 0) {
            for (int i = 0; i < paramCnt; i++) {
                SysParam sysParam = new SysParam(unpacker);
                ctx.getSystemParameters().put(sysParam.getParamId(), sysParam);
            }
        }
    }

    private void processStoredProcedure() throws Exception {
        unpacker.setBuffer(inBound.take());

        // session parameters
        readSessionParameter(unpacker);

        // prepare
        if (prepareArgs == null) {
            prepareArgs = new PrepareArgs(unpacker);
        } else {
            prepareArgs.readArgs(unpacker);
        }

        int tid = unpacker.unpackInt();

        ctx.checkTranId(tid);

        StoredProcedure procedure = makeStoredProcedure(unpacker);

        Value result = procedure.invoke();

        /* send results */
        sendResult(result, procedure);
    }

    private void writeJar(CompiledCodeSet codeSet, OutputStream jarStream) throws IOException {
        JarArchiveOutputStream jaos = null;
        try {
            jaos = new JarArchiveOutputStream(new BufferedOutputStream(jarStream));

            for (CompiledCode cc : codeSet.codeMap.values()) {
                JarArchiveEntry jae = new JarArchiveEntry(cc.getClassNameWithExtention());
                byte[] arr = cc.getByteCode();
                jae.setSize(arr.length);
                jaos.putArchiveEntry(jae);
                jaos.write(arr);
                jaos.flush();

                jaos.closeArchiveEntry();
            }
        } catch (IOException e) {
            throw e;
        } finally {
            if (jaos != null) {
                jaos.flush();
                jaos.finish();
                jaos.close();
            }
        }
    }

    private void processBootstrap() throws Exception {
        unpacker.setBuffer(inBound.take());

        int result = 1; // failed
        try {
            BootstrapRequest request = new BootstrapRequest(unpacker);
            Server.bootstrap(request);
            result = 0; // no error
        } catch (Exception e) {
            // ignore, 1 will be returned
            Server.log(e);
        }

        resultBuffer.clear(); /* prepare to put */
        packer.setBuffer(resultBuffer);
        packer.packInt(result);
        resultBuffer = packer.getBuffer();
        writeReply(resultBuffer);
    }

    private void processCompile() throws Exception {

        unpacker.setBuffer(inBound.take());

        // session parameters
        readSessionParameter(unpacker);
        CompileResponse response = null;

        try {
            CompileRequest request = new CompileRequest(unpacker);

            // a check with correlation names is not translated, so it has nothing to compile with
            // javac
            boolean checkOnly = !request.correlationNames.isEmpty();

            Set<String> referencedClasses = new HashSet<>();
            StringBuilder javaCode = new StringBuilder();
            response = PlcsqlCompilerMain.compilePLCSQL(request, referencedClasses, javaCode);
            if (response.errCode == 0 && !checkOnly) {
                switch (response.type) {
                    case CompileRequest.PLCSQL_COMPILE_TYPE_SP:
                    case CompileRequest.PLCSQL_COMPILE_TYPE_PKG_SPEC:
                        MemoryJavaCompiler compiler = new MemoryJavaCompiler();
                        String translated = javaCode.toString();
                        SourceCode sCode = new SourceCode(response.className, translated);

                        // dump translated code into $CUBRID_TMP
                        if (Context.getSystemParameterBool(SysParam.STORED_PROCEDURE_DUMP_ICODE)) {

                            Path dirPath = Paths.get(Server.getConfig().getTmpPath() + "/icode");
                            if (Files.notExists(dirPath)) {
                                Files.createDirectories(dirPath);
                            }

                            Path path = dirPath.resolve(response.className + ".java");
                            Files.write(path, translated.getBytes(Context.getSessionCharset()));
                        }

                        CompiledCodeSet codeSet = compiler.compile(sCode);

                        byte[] data = null;

                        // write to persistent
                        ByteArrayOutputStream baos = new ByteArrayOutputStream();
                        writeJar(codeSet, baos);
                        data = baos.toByteArray();

                        response.setCompiledCode(Base64.getEncoder().encode(data));
                        break;

                    case CompileRequest.PLCSQL_COMPILE_TYPE_PKG_BODY:
                        // do not compile: the request is just for syntax check
                }
            }
        } catch (Exception e) {
            boolean hasExceptionMessage = (e.getMessage() != null && !e.getMessage().isEmpty());
            response =
                    new CompileResponse(
                            -1,
                            0,
                            0,
                            hasExceptionMessage ? e.getMessage() : "unknown compile error");
        } finally {
            CUBRIDPacker packer = new CUBRIDPacker(ByteBuffer.allocate(1024));

            response.pack(packer);
            Context.getCurrentExecuteThread()
                    .writeReply(packCommand(RequestCode.COMPILE, packer.getBuffer()));
        }
    }

    private StoredProcedure makeStoredProcedure(CUBRIDUnpacker unpacker) throws Exception {
        String methodSig = unpacker.unpackCString();
        String compileId = unpacker.unpackCString();
        String authUser = unpacker.unpackCString();
        int lang = unpacker.unpackInt();
        int paramCount = unpacker.unpackInt();

        Value[] arguments = prepareArgs.getArgs();
        for (int i = 0; i < paramCount; i++) {
            int mode = unpacker.unpackInt();
            int type = unpacker.unpackInt();
            Value val = arguments[i];

            val.setMode(mode);
            val.setDbType(type);
        }
        int returnType = unpacker.unpackInt();

        boolean transactionControl = unpacker.unpackBool();
        getCurrentContext().setTransactionControl(transactionControl);

        serverSideSqlForbidden = unpacker.unpackBool();

        storedProcedure =
                new StoredProcedure(methodSig, compileId, lang, authUser, arguments, returnType);

        return storedProcedure;
    }

    private void returnOutArgs(StoredProcedure sp, CUBRIDPacker packer)
            throws IOException, ExecuteException, TypeMismatchException {
        Value[] args = sp.getArgs();
        for (int i = 0; args != null && i < args.length; i++) {
            if (args[i].getMode() > Value.IN) {
                Value v = sp.makeOutValue(i);
                packer.packValue(v, args[i].getDbType());
            }
        }
    }

    private void sendResult(Value result, StoredProcedure procedure)
            throws IOException, ExecuteException, TypeMismatchException {
        resultBuffer.clear(); /* prepare to put */
        packer.setBuffer(resultBuffer);

        packer.packInt(RequestCode.RESULT);
        packer.align(DataUtilities.MAX_ALIGNMENT);
        packer.packValue(result, procedure.getReturnType());
        returnOutArgs(procedure, packer);

        resultBuffer = packer.getBuffer();
        writeReply(resultBuffer);
    }

    private ByteBuffer packCommand(int code, ByteBuffer buffer) {
        resultBuffer.clear(); /* prepare to put */
        packer.setBuffer(resultBuffer);

        packer.packInt(code);
        packer.align(DataUtilities.MAX_ALIGNMENT);
        packer.packPrimitiveBytes(buffer);

        resultBuffer = packer.getBuffer();
        return resultBuffer;
    }

    public static final String SERVER_SIDE_SQL_REFUSED_MSG =
            "cannot execute SQL on the server-side connection: the stored procedure is declared"
                    + " PARALLEL_ENABLE or is running in a parallel query worker";

    private void sendError(String exception) throws IOException {
        resultBuffer.clear();
        packer.setBuffer(resultBuffer);

        packer.packInt(RequestCode.ERROR);
        packer.align(DataUtilities.MAX_ALIGNMENT);
        packer.packString(exception);

        resultBuffer = packer.getBuffer();
        writeReply(resultBuffer);
    }
}

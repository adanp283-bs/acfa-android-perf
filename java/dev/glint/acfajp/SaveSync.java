package dev.glint.acfajp;

import java.io.*;
import java.net.*;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.file.Files;
import java.security.*;
import java.text.SimpleDateFormat;
import java.util.*;
import java.util.regex.Pattern;
import java.util.zip.*;

import static java.nio.charset.StandardCharsets.UTF_8;
import static java.nio.file.LinkOption.NOFOLLOW_LINKS;

/** Private savedata store shared by the document picker and the foreground HTTP server. */
public final class SaveSync {
    private SaveSync() {}
    private static final int LIMIT = 64 << 20, MAX_ENTRIES = 256;
    private static final String SFO = "PARAM.SFO";
    private static final Pattern DIR = Pattern.compile("[A-Z0-9_-]{1,31}");
    private static final Pattern FILE = Pattern.compile("[A-Z0-9_-]{1,8}(?:\\.[A-Z0-9_-]{1,3})?");

    public static boolean isValidSaveDirName(String name) {
        return name != null && DIR.matcher(name).matches();
    }

    public static boolean isValidSaveFileName(String name) {
        return name != null && !"PARAM.PFD".equals(name) && FILE.matcher(name).matches();
    }

    private static void require(boolean ok, String message) throws IOException {
        if (!ok) throw new IOException(message);
    }

    private static boolean directory(File f) {
        return Files.isDirectory(f.toPath(), NOFOLLOW_LINKS);
    }

    private static boolean complete(File dir) {
        return directory(dir) && Files.isRegularFile(new File(dir, SFO).toPath(), NOFOLLOW_LINKS);
    }

    private static File[] children(File dir) throws IOException {
        File[] files = dir.listFiles();
        require(files != null, "无法读取存档目录");
        Arrays.sort(files);
        return files;
    }

    private static void remove(File f) throws IOException {
        if (directory(f)) for (File child : children(f)) remove(child);
        Files.deleteIfExists(f.toPath());
    }

    private static void rename(File from, File to) throws IOException {
        require(from.renameTo(to), "存档目录重命名失败");
    }

    public static synchronized void repairInterrupted(File root) throws IOException {
        require(directory(root) || root.mkdirs(), "无法创建存档目录");
        for (File file : children(root)) {
            String name = file.getName();
            if (name.matches("sync-[0-9]+\\.tmp") && file.isFile()) {
                Files.delete(file.toPath());
                continue;
            }
            if (!name.matches("\\.[A-Z0-9_-]{1,31}\\.(new|old)")) continue;
            String slot = name.substring(1, name.length() - 4);
            File current = new File(root, slot);
            File staged = new File(root, "." + slot + ".new");
            File old = new File(root, "." + slot + ".old");
            if (!Files.exists(current.toPath(), NOFOLLOW_LINKS)) {
                if (complete(staged)) rename(staged, current);
                else if (complete(old)) rename(old, current);
            }
            remove(staged);
            if (complete(current)) remove(old);
        }
    }

    private static List<File> slots(File root, String filter) throws IOException {
        List<File> result = new ArrayList<>();
        for (File d : children(root)) {
            if (isValidSaveDirName(d.getName()) && complete(d)
                    && ("*".equals(filter) || filter.equals(d.getName()))) result.add(d);
        }
        return result;
    }

    private static List<File> files(File dir, boolean replacing) throws IOException {
        List<File> result = new ArrayList<>();
        for (File f : children(dir)) {
            if (isValidSaveFileName(f.getName()) && Files.isRegularFile(f.toPath(), NOFOLLOW_LINKS))
                result.add(f);
            else require(!replacing, "原存档含无法备份的文件，已取消覆盖");
        }
        return result;
    }

    public static synchronized String summary(File root) throws IOException {
        List<File> list = slots(root, "*");
        long latest = 0;
        for (File dir : list) for (File f : files(dir, false)) latest = Math.max(latest, f.lastModified());
        return "平板存档   " + list.size() + " 组" + (list.isEmpty() ? "" :
                "    最近更新   " + new SimpleDateFormat("yyyy-MM-dd HH:mm", Locale.ROOT).format(new Date(latest)));
    }

    private static long copy(InputStream in, OutputStream out, long limit, CRC32 crc) throws IOException {
        byte[] buf = new byte[32768];
        long size = 0;
        for (int n; (n = in.read(buf)) != -1;) {
            if (Thread.currentThread().isInterrupted()) throw new InterruptedIOException();
            size += n;
            require(size <= limit, "存档超过大小限制");
            if (crc != null) crc.update(buf, 0, n);
            if (out != null) out.write(buf, 0, n);
        }
        return size;
    }

    // Check the whole selection before sending successful HTTP headers or starting a ZIP.
    private static List<File> exportFiles(List<File> dirs, boolean backup) throws IOException {
        List<File> selected = new ArrayList<>();
        long remaining = LIMIT;
        for (File dir : dirs) {
            for (File file : files(dir, backup)) {
                require(selected.size() < MAX_ENTRIES, "存档文件超过 256 项");
                require(file.length() <= remaining, "存档超过 64 MiB");
                remaining -= file.length();
                selected.add(file);
            }
        }
        return selected;
    }

    // STORED also works with the PC toolchain's Python without zlib.
    private static void writeZip(List<File> selected, OutputStream out) throws IOException {
        long remaining = LIMIT;
        try (ZipOutputStream zip = new ZipOutputStream(new BufferedOutputStream(out))) {
            for (File file : selected) {
                CRC32 crc = new CRC32();
                long size;
                try (InputStream in = new FileInputStream(file)) {
                    size = copy(in, null, remaining, crc);
                }
                remaining -= size;
                ZipEntry e = new ZipEntry(file.getParentFile().getName() + "/" + file.getName());
                e.setTime(file.lastModified());
                // DOS time has 2-second granularity. Match the PC client's NTFS UTC field.
                long ticks = (file.lastModified() + 11644473600000L) * 10000L;
                e.setExtra(ByteBuffer.allocate(36).order(ByteOrder.LITTLE_ENDIAN)
                        .putShort((short)10).putShort((short)32).putInt(0)
                        .putShort((short)1).putShort((short)24)
                        .putLong(ticks).putLong(ticks).putLong(ticks).array());
                e.setMethod(ZipEntry.STORED);
                e.setSize(size);
                e.setCrc(crc.getValue());
                zip.putNextEntry(e);
                try (InputStream in = new FileInputStream(file)) {
                    copy(in, zip, size, null);
                }
                zip.closeEntry();
            }
        }
    }

    public static synchronized int exportAllToZip(File root, OutputStream out) throws IOException {
        repairInterrupted(root);
        List<File> dirs = slots(root, "*");
        writeZip(exportFiles(dirs, false), out);
        return dirs.size();
    }

    private static void backup(File dir, File backups) throws IOException {
        require(complete(dir), "原存档不完整，已取消覆盖");
        require(directory(backups) || backups.mkdirs(), "无法创建备份目录");
        String stem = dir.getName() + "-" +
                new SimpleDateFormat("yyyyMMdd-HHmmss", Locale.ROOT).format(new Date());
        File dest = new File(backups, stem + ".zip");
        for (int i = 1; dest.exists(); i++) dest = new File(backups, stem + "-" + i + ".zip");
        File tmp = File.createTempFile("backup-", ".tmp", backups);
        try {
            writeZip(exportFiles(Collections.singletonList(dir), true), new FileOutputStream(tmp));
            rename(tmp, dest);
        } finally {
            Files.deleteIfExists(tmp.toPath());
        }
        List<File> list = new ArrayList<>();
        for (File f : children(backups))
            if (f.isFile() && f.getName().matches("[A-Z0-9_-]{1,31}-[0-9]{8}-[0-9]{6}(-[0-9]+)?\\.zip"))
                list.add(f);
        list.sort(Comparator.comparingLong(File::lastModified).reversed());
        for (int i = 10; i < list.size(); i++) Files.delete(list.get(i).toPath());
    }

    private static void commit(File root, File backups, String name, File staged) throws IOException {
        File current = new File(root, name), old = new File(root, "." + name + ".old");
        require(!Files.exists(old.toPath(), NOFOLLOW_LINKS), "存在未恢复的旧存档");
        if (Files.exists(current.toPath(), NOFOLLOW_LINKS)) {
            backup(current, backups);
            rename(current, old);
        }
        try {
            rename(staged, current);
        } catch (IOException failure) {
            if (old.exists()) rename(old, current);
            throw failure;
        }
        remove(old);
    }

    public static int importFromZip(File root, File backups, InputStream in) throws IOException {
        return importSlots(root, backups, in, -1).size();
    }

    private static synchronized List<String> importSlots(File root, File backups, InputStream in,
                                                         long length) throws IOException {
        repairInterrupted(root);
        // Require a complete central directory, including for a disconnected HTTP sender.
        File archive = File.createTempFile("sync-", ".tmp", root);
        Map<String, File> staged = new LinkedHashMap<>();
        try {
            try (OutputStream out = new FileOutputStream(archive)) {
                if (length < 0) copy(in, out, LIMIT + (1 << 20), null);
                else {
                    byte[] buf = new byte[32768];
                    while (length > 0) {
                        int n = in.read(buf, 0, (int)Math.min(buf.length, length));
                        require(n > 0, "上传中断");
                        out.write(buf, 0, n);
                        length -= n;
                    }
                }
            }
            try (ZipFile zip = new ZipFile(archive)) {
                require(zip.size() > 0 && zip.size() <= MAX_ENTRIES, "ZIP 条目数无效");
                Map<String, Map<String, ZipEntry>> groups = new LinkedHashMap<>();
                Set<String> seen = new HashSet<>();
                long remaining = LIMIT;
                for (Enumeration<? extends ZipEntry> it = zip.entries(); it.hasMoreElements();) {
                    ZipEntry e = it.nextElement();
                    String[] p = e.getName().split("/", -1);
                    require(p.length == 2 && isValidSaveDirName(p[0]) && seen.add(e.getName()),
                            "非法或重复的 ZIP 路径");
                    Map<String, ZipEntry> group = groups.computeIfAbsent(p[0], k -> new LinkedHashMap<>());
                    if (e.isDirectory()) {
                        require(e.getSize() == 0, "无效的 ZIP 目录");
                        continue;
                    }
                    require(isValidSaveFileName(p[1]), "非法存档文件名");
                    require(e.getSize() >= 0 && e.getSize() <= remaining, "存档超过 64 MiB");
                    remaining -= e.getSize();
                    group.put(p[1], e);
                }
                for (Map.Entry<String, Map<String, ZipEntry>> slot : groups.entrySet()) {
                    String name = slot.getKey();
                    Map<String, ZipEntry> group = slot.getValue();
                    ZipEntry marker = group.remove(SFO);
                    require(marker != null, "存档缺少 PARAM.SFO");
                    File dir = new File(root, "." + name + ".new");
                    require(dir.mkdir(), "无法创建临时存档");
                    staged.put(name, dir);
                    // Write the marker last, but keep it hidden until every slot passes CRC.
                    group.put(".marker", marker);
                    for (Map.Entry<String, ZipEntry> item : group.entrySet()) {
                        File file = new File(dir, item.getKey());
                        ZipEntry e = item.getValue();
                        CRC32 crc = new CRC32();
                        try (InputStream data = zip.getInputStream(e);
                             OutputStream out = new FileOutputStream(file)) {
                            require(copy(data, out, e.getSize(), crc) == e.getSize()
                                    && crc.getValue() == e.getCrc(), "ZIP 校验失败");
                        }
                        if (e.getTime() >= 0) require(file.setLastModified(e.getTime()), "无法恢复时间");
                    }
                }
            }
            for (Map.Entry<String, File> slot : staged.entrySet()) {
                File dir = slot.getValue();
                rename(new File(dir, ".marker"), new File(dir, SFO));
                commit(root, backups, slot.getKey(), dir);
            }
            return new ArrayList<>(staged.keySet());
        } finally {
            Files.deleteIfExists(archive.toPath());
            for (File dir : staged.values()) remove(dir);
        }
    }

    private static String sha256(File file) throws IOException {
        MessageDigest digest;
        try {
            digest = MessageDigest.getInstance("SHA-256");
        } catch (NoSuchAlgorithmException e) {
            throw new AssertionError(e);
        }
        try (InputStream in = new DigestInputStream(new FileInputStream(file), digest)) {
            copy(in, null, LIMIT, null);
        }
        StringBuilder hex = new StringBuilder(64);
        for (byte b : digest.digest()) hex.append(Integer.toHexString((b & 255) + 256), 1, 3);
        return hex.toString();
    }

    private static synchronized String manifest(File root) throws IOException {
        // Only validated ASCII names are interpolated into JSON.
        StringJoiner saves = new StringJoiner(",");
        for (File dir : slots(root, "*")) {
            long bytes = 0, latest = 0;
            StringJoiner entries = new StringJoiner(",");
            for (File f : files(dir, false)) {
                latest = Math.max(latest, f.lastModified());
                bytes += f.length();
                entries.add("{\"name\":\"" + f.getName() + "\",\"size\":" + f.length()
                        + ",\"mtimeMs\":" + f.lastModified() + ",\"sha256\":\"" + sha256(f) + "\"}");
            }
            saves.add("{\"dir\":\"" + dir.getName() + "\",\"mtimeMs\":" + latest
                    + ",\"totalBytes\":" + bytes + ",\"files\":[" + entries + "]}");
        }
        return "{\"app\":\"ACFA-Perf\",\"version\":\"0.13\",\"saves\":[" + saves + "]}";
    }

    private static final String PAGE = "<!doctype html><html lang=zh-CN><meta charset=utf-8>"
        + "<meta name=viewport content='width=device-width,initial-scale=1'><title>ACFA 存档同步</title>"
        + "<style>body{background:#0b141b;color:#f3f8fc;font:16px/1.7 system-ui;margin:6vh auto;"
        + "max-width:650px;padding:20px}h1,output{color:#f6bf73}section{padding:18px;background:#1a222b;"
        + "border-radius:12px;margin:16px 0}button,input{font:inherit;padding:8px;margin:4px 0;"
        + "border:0;border-radius:6px;max-width:95%}button{background:#f6bf73;cursor:pointer}"
        + "pre{white-space:pre-wrap;overflow-wrap:anywhere}</style><h1>ACFA · 存档同步</h1>"
        + "<label>平板上的 6 位配对码 <input id=pin type=password inputmode=numeric maxlength=6 size=8></label> "
        + "<button id=list>查看平板存档</button><section><pre id=slots>输入配对码后查看存档</pre>"
        + "<button id=download>下载全部存档 ZIP</button></section><section>"
        + "导入时会先备份同名存档。<br><input type=file id=file accept='.zip,application/zip'> "
        + "<button id=upload>导入存档 ZIP</button></section><output id=msg></output>"
        + "<script>const el=id=>document.getElementById(id);"
        + "async function api(path,body){let pin=el('pin').value;if(!/^[0-9]{6}$/.test(pin))throw Error('请输入 6 位配对码');"
        + "let r=await fetch('/api/'+path,{headers:{'X-Sync-Pin':pin},method:body?'POST':'GET',body});"
        + "if(!r.ok)throw Error(r.status===403?'配对码错误':r.status===413?'ZIP 超过 64 MiB':'操作失败，请检查存档和连接');return r}"
        + "function click(id,fn){el(id).onclick=async()=>{el('msg').textContent='处理中…';try{el('msg').textContent=await fn()||''}"
        + "catch(e){el('msg').textContent=e.message}}}"
        + "async function list(){let data=await(await api('manifest')).json();el('slots').textContent=data.saves.map("
        + "s=>s.dir+'   '+new Date(s.mtimeMs).toLocaleString()+'   '+s.totalBytes+' 字节').join('\\n')||'暂无存档'}"
        + "click('list',list);click('download',async()=>{let a=document.createElement('a');"
        + "a.href=URL.createObjectURL(await(await api('download?dir=*')).blob());a.download='ACFA-savedata.zip';"
        + "a.click();setTimeout(()=>URL.revokeObjectURL(a.href),30000);return '已开始下载'});"
        + "click('upload',async()=>{let f=el('file').files[0];if(!f)throw Error('请选择 ZIP 文件');"
        + "if(!confirm('确认导入并覆盖平板上的同名存档？'))return;"
        + "let data=await(await api('upload',f)).json();await list();return '已导入 '+data.imported.length+' 组存档'})</script></html>";

    public static final class SyncServer implements Closeable {
        private final File root, backups;
        private final ServerSocket listener;
        private final Thread worker;
        private volatile Socket client;
        private final String pin = String.format(Locale.ROOT, "%06d", new SecureRandom().nextInt(1000000));
        private final Runnable changed;

        public SyncServer(File root, File backups) throws IOException {
            this(root, backups, () -> {});
        }

        public SyncServer(File root, File backups, Runnable changed) throws IOException {
            this.root = root;
            this.backups = backups;
            this.changed = changed;
            repairInterrupted(root);
            ServerSocket server;
            try {
                server = new ServerSocket(18765);
            } catch (BindException busy) {
                server = new ServerSocket(0);
            }
            listener = server;
            worker = new Thread(this::serve, "ACFA-save-sync");
            worker.start();
        }

        public int port() { return listener.getLocalPort(); }
        public String pin() { return pin; }

        public List<String> urls() throws SocketException {
            List<String> urls = new ArrayList<>();
            Enumeration<NetworkInterface> nets = NetworkInterface.getNetworkInterfaces();
            while (nets != null && nets.hasMoreElements()) {
                NetworkInterface net = nets.nextElement();
                for (InetAddress addr : Collections.list(net.getInetAddresses())) {
                    if (addr instanceof Inet4Address && !addr.isLoopbackAddress())
                        urls.add("http://" + addr.getHostAddress() + ":" + port());
                }
            }
            return urls;
        }

        private void serve() {
            while (!listener.isClosed()) {
                try (Socket socket = listener.accept()) {
                    client = socket;
                    if (listener.isClosed()) break;
                    socket.setSoTimeout(5000);
                    handle(new BufferedInputStream(socket.getInputStream()), socket.getOutputStream());
                } catch (IOException | RuntimeException ignored) {
                    // A closed connection or malformed request must not stop the next transfer.
                } finally {
                    client = null;
                }
            }
        }

        @Override public void close() {
            try { listener.close(); } catch (IOException ignored) {}
            Socket active = client;
            if (active != null) try { active.close(); } catch (IOException ignored) {}
            worker.interrupt();
            boolean interrupted = false;
            while (worker.isAlive()) {
                try { worker.join(); } catch (InterruptedException e) { interrupted = true; }
            }
            if (interrupted) Thread.currentThread().interrupt();
        }

        private static void headers(OutputStream out, String status, String type, String extra) throws IOException {
            out.write(("HTTP/1.1 " + status + "\r\nConnection: close\r\nCache-Control: no-store\r\n"
                    + "X-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY\r\nContent-Type: "
                    + type + "\r\n" + extra + "\r\n").getBytes(UTF_8));
        }

        private static void reply(OutputStream out, String status, String text) throws IOException {
            byte[] data = text.getBytes(UTF_8);
            String type = text.startsWith("<!doctype") ? "text/html" : text.startsWith("{") ? "application/json" : "text/plain";
            headers(out, status, type + "; charset=utf-8", "Content-Length: " + data.length + "\r\n");
            out.write(data);
        }

        private static String line(InputStream in) throws IOException {
            StringBuilder value = new StringBuilder();
            while (value.length() < 4096) {
                int b = in.read();
                if (b < 0) throw new EOFException();
                if (b == '\n') return value.toString().trim();
                value.append((char)b);
            }
            throw new IOException("HTTP header too long");
        }

        private void handle(InputStream in, OutputStream out) throws IOException {
            String[] request = line(in).split(" ");
            if (request.length != 3) return;
            String[] target = request[1].split("\\?", 2);
            String path = target[0];
            Map<String, String> query = new HashMap<>(), fields = new HashMap<>();
            if (target.length == 2) for (String part : target[1].split("&")) {
                String[] kv = part.split("=", 2);
                if (kv.length == 2) {
                    try {
                        query.put(kv[0], URLDecoder.decode(kv[1], "UTF-8"));
                    } catch (IllegalArgumentException e) {
                        reply(out, "400 Bad Request", "地址无效");
                        return;
                    }
                }
            }
            for (int i = 0; ; i++) {
                String field = line(in);
                if (field.isEmpty()) break;
                int colon = field.indexOf(':');
                if (i >= 64 || colon <= 0) return;
                String key = field.substring(0, colon).toLowerCase(Locale.ROOT);
                if (fields.put(key, field.substring(colon + 1).trim()) != null && key.equals("content-length")) return;
            }
            boolean get = request[0].equals("GET");
            if (get && path.equals("/")) {
                reply(out, "200 OK", PAGE);
            } else if (path.startsWith("/api/") && !pin.equals(fields.get("x-sync-pin"))
                    && !pin.equals(query.get("pin"))) {
                reply(out, "403 Forbidden", "配对码错误");
            } else if (get && path.equals("/api/manifest")) {
                reply(out, "200 OK", manifest(root));
            } else if (get && path.equals("/api/download")) {
                String name = query.get("dir");
                if (!"*".equals(name) && !isValidSaveDirName(name)) {
                    reply(out, "400 Bad Request", "无效的存档名");
                    return;
                }
                List<File> dirs = slots(root, name);
                if (!"*".equals(name) && dirs.isEmpty()) {
                    reply(out, "404 Not Found", "找不到存档");
                    return;
                }
                List<File> selected;
                try {
                    selected = exportFiles(dirs, false);
                } catch (IOException e) {
                    reply(out, "413 Payload Too Large", "请分组下载存档");
                    return;
                }
                headers(out, "200 OK", "application/zip",
                        "Content-Disposition: attachment; filename=ACFA-savedata.zip\r\n");
                writeZip(selected, out);
            } else if (request[0].equals("POST") && path.equals("/api/upload")) {
                String size = fields.getOrDefault("content-length", "");
                if (!size.matches("[0-9]{1,18}") || fields.containsKey("transfer-encoding")) {
                    reply(out, "411 Length Required", "需要 Content-Length");
                    return;
                }
                long length = Long.parseLong(size);
                if (length > LIMIT) {
                    reply(out, "413 Payload Too Large", "ZIP 超过 64 MiB");
                    return;
                }
                if ("100-continue".equalsIgnoreCase(fields.get("expect")))
                    out.write("HTTP/1.1 100 Continue\r\n\r\n".getBytes(UTF_8));
                List<String> imported;
                try {
                    imported = importSlots(root, backups, in, length);
                } catch (IOException | IllegalArgumentException e) {
                    reply(out, "400 Bad Request", "导入失败，请检查 ZIP 和存储空间");
                    return;
                }
                changed.run();
                reply(out, "200 OK", "{\"ok\":true,\"imported\":[\"" + String.join("\",\"", imported) + "\"]}");
            } else reply(out, "404 Not Found", "找不到页面");
        }
    }
}

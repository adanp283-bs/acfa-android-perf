package dev.glint.acfajp;
import android.content.Context;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.system.Os;
import java.io.*;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.*;

final class Disc {
    static final String NAME="ACFA-JP.acfadata";
    static String hex(byte[] data){
        StringBuilder s=new StringBuilder();
        for(byte x:data) s.append(Character.forDigit((x>>4)&15,16)).append(Character.forDigit(x&15,16));
        return s.toString();
    }
    static ParcelFileDescriptor open(Context c,Uri uri) throws Exception {
        byte[] ref=new byte[128], actual=new byte[128];
        try(DataInputStream in=new DataInputStream(c.getAssets().open("pack.hdr"))){in.readFully(ref);}
        long size=Long.parseLong(new String(ref,StandardCharsets.US_ASCII).split("\n")[2]);
        ParcelFileDescriptor fd=c.getContentResolver().openFileDescriptor(uri,"r");
        if(fd==null)throw new IOException("无法读取文件，请选择本机存储中的数据包。");
        try{
            if(fd.getStatSize()!=size)throw new IOException("文件大小不符。请确认 "+NAME+" 已完整复制到本机存储。");
            if(Os.pread(fd.getFileDescriptor(),actual,0,128,0)!=128||!Arrays.equals(ref,actual))
                throw new IOException("数据包与此版本不匹配。请选择随安装包提供的 "+NAME+"。");
            return fd;
        }catch(Exception ex){fd.close();throw ex;}
    }
    private static String digest(InputStream in,OutputStream out) throws Exception{
        MessageDigest h=MessageDigest.getInstance("SHA-256");
        byte[] buf=new byte[131072];
        int n;
        while((n=in.read(buf))!=-1){
            h.update(buf,0,n);
            if(out!=null)out.write(buf,0,n);
        }
        return hex(h.digest());
    }
    static void prepare(Context c) throws Exception{
        File base=new File(c.getFilesDir(),"boot");
        LinkedHashMap<String,String> files=new LinkedHashMap<>();
        try(BufferedReader r=new BufferedReader(new InputStreamReader(c.getAssets().open("boot.tsv"),StandardCharsets.UTF_8))){
            for(String s;(s=r.readLine())!=null;){
                String[] col=s.split("\t");
                files.put("boot/"+col[1],col[0]);
            }
        }
        try(BufferedReader r=new BufferedReader(new InputStreamReader(c.getAssets().open("pack.hdr"),StandardCharsets.US_ASCII))){
            r.readLine();files.put("index.tsv",r.readLine());
        }
        files.put("pack.hdr",null);
        files.put("boot.tsv",null);
        for(Map.Entry<String,String> item:files.entrySet()){
            String name=item.getKey(),expected=item.getValue();
            File dst=new File(base,name.startsWith("boot/")?name.substring(5):name);
            if(expected!=null&&dst.isFile()){
                try(InputStream in=new FileInputStream(dst)){if(expected.equals(digest(in,null)))continue;}
            }
            File dir=dst.getParentFile();
            if(!dir.isDirectory()&&!dir.mkdirs())throw new IOException("无法创建游戏目录。");
            File tmp=new File(dir,dst.getName()+".tmp");
            try(InputStream in=c.getAssets().open(name); FileOutputStream out=new FileOutputStream(tmp)){
                String got=digest(in,out);
                if(expected!=null&&!expected.equals(got))throw new IOException("启动文件校验失败  "+name);
                out.getFD().sync();
            }
            Os.rename(tmp.getPath(),dst.getPath());
        }
    }
    static File log(Context c){return new File(c.getFilesDir(),"logs/acfa.log");}
}

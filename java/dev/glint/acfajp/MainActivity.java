package dev.glint.acfajp;
import android.app.*;
import android.content.*;
import android.graphics.*;
import android.graphics.drawable.*;
import android.net.Uri;
import android.os.*;
import android.util.TypedValue;
import android.view.*;
import android.widget.*;
import java.io.*;

public class MainActivity extends Activity {
    static final int PICK=1,LOG=2,EXPORT=3,IMPORT=4;
    static final int PAPER=0xfff3f8fc, DIM=0xff9eafbc, AMBER=0xfff6bf73, NAVY=0xff0b141b;
    TextView state,info;
    Button launch,pick,save,sync;
    Uri data;
    boolean pending,launched;
    int scalePct,targetFps;
    int dp(int v){return Math.round(getResources().getDisplayMetrics().density*v);}
    TextView label(LinearLayout parent,String text,int size,int color,boolean bold){
        TextView t=new TextView(this);
        t.setText(text);
        t.setTextSize(TypedValue.COMPLEX_UNIT_SP,size);
        t.setTextColor(color);
        t.setTypeface(Typeface.create(bold?"sans-serif-medium":"sans-serif",Typeface.NORMAL));
        t.setIncludeFontPadding(false);
        parent.addView(t);
        return t;
    }
    Button button(LinearLayout parent,String text,boolean primary){
        Button b=new Button(this);
        b.setAllCaps(false); b.setText(text); b.setTextSize(15);
        b.setTextColor(primary?NAVY:PAPER);
        b.setPadding(dp(10),0,dp(10),0);
        GradientDrawable g=new GradientDrawable();
        g.setCornerRadius(dp(7));g.setColor(primary?AMBER:0xff2c3946);
        b.setBackground(new RippleDrawable(android.content.res.ColorStateList.valueOf(0x559eafbc),g,null));
        LinearLayout.LayoutParams lp=new LinearLayout.LayoutParams(-1,dp(48));lp.topMargin=dp(10);
        parent.addView(b,lp);return b;
    }
    void enable(Button b,boolean on){b.setEnabled(on);b.setAlpha(on?1f:.37f);}
    void update(String message){
        boolean ok=data!=null;
        state.setText(pending?"正在读取文件":ok?"数据包就绪":"选择游戏数据");
        state.setTextColor(ok?AMBER:PAPER);
        info.setText(message);
        enable(launch,ok&&!pending&&!launched&&!transferring);enable(pick,!pending);
        pick.setText(ok?"更换数据包":"选择数据包");
        enable(save,Disc.log(this).isFile());
    }
    void report(String message){Toast.makeText(this,message,Toast.LENGTH_LONG).show();}
    void check(Uri u,boolean persist){
        pending=true;update(Disc.NAME);
        new Thread(()->{
            try{
                Disc.open(this,u).close();
                if(persist)getContentResolver().takePersistableUriPermission(u,Intent.FLAG_GRANT_READ_URI_PERMISSION);
                getPreferences(0).edit().putString("disc",u.toString()).apply();
                runOnUiThread(()->{
                    if(isDestroyed())return;
                    if(data!=null&&!data.equals(u))try{getContentResolver().releasePersistableUriPermission(data,1);}catch(Exception ignored){}
                    pending=false;data=u;update(Disc.NAME+"     /     18.38 GB");
                });
            }catch(Exception ex){
                runOnUiThread(()->{
                    pending=false;
                    if(!persist)getPreferences(0).edit().remove("disc").apply();
                    update(data!=null?Disc.NAME:"请在本机存储中选择 "+Disc.NAME);
                    report(ex instanceof IOException?ex.getMessage():"没有读取权限，请重新选择本机文件。");
                });
            }
        },"ACFA-disc").start();
    }
    static void immersive(Activity a){
        WindowInsetsController c=a.getWindow().getInsetsController();
        if(c!=null){
            c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
            c.hide(WindowInsets.Type.systemBars());
        }
    }
    LinearLayout resolutionRow;
    void showResolution(){
        Rect b=getWindowManager().getCurrentWindowMetrics().getBounds();
        int landW=Math.max(b.width(),b.height()), landH=Math.min(b.width(),b.height());
        int nativeW=Math.min(landW,Math.round(landH*16f/9f));
        int nativeScale=Math.max(100,Math.min(225,Math.round(nativeW*100f/1280f)));
        int dispNativeW=(1280*nativeScale+50)/100, dispNativeH=(720*nativeScale+50)/100;
        SharedPreferences prefs=getPreferences(0);
        int previous=prefs.getInt("scalePct",150);
        boolean useNative=prefs.getBoolean("nativeResolution",previous!=150 && previous!=100);
        scalePct=useNative?nativeScale:previous;
        if(scalePct!=previous)
            prefs.edit().putInt("scalePct",scalePct).putBoolean("nativeResolution",useNative).apply();
        resolutionRow.removeAllViews();
        resolutionButton(nativeScale==150?"原生 1080p":"1080p",1920,1080,150,false,scalePct==150);
        if(nativeScale!=150)
            resolutionButton("原生",dispNativeW,dispNativeH,nativeScale,true,useNative);
        resolutionButton("720p",1280,720,100,false,scalePct==100&&!useNative);
    }
    void resolutionButton(String title,int width,int height,int scale,boolean nativeMode,boolean selected){
        Button b=button(resolutionRow,title+"\n"+width+"×"+height,selected);
        b.setSelected(selected);
        b.setPadding(dp(2),0,dp(2),0);
        b.setMaxLines(2);
        b.setAutoSizeTextTypeUniformWithConfiguration(9,15,1,TypedValue.COMPLEX_UNIT_SP);
        LinearLayout.LayoutParams lp=new LinearLayout.LayoutParams(0,dp(56),1);
        if(resolutionRow.getChildCount()>1)lp.leftMargin=dp(6);
        b.setLayoutParams(lp);
        b.setOnClickListener(v->{
            getPreferences(0).edit().putInt("scalePct",scale).putBoolean("nativeResolution",nativeMode).apply();
            showResolution();
        });
    }
    @Override public void onConfigurationChanged(android.content.res.Configuration config){
        super.onConfigurationChanged(config);
        showResolution();
    }

    File saves,backups;
    AlertDialog syncDialog;
    volatile SaveSync.SyncServer server;
    Thread starting;
    boolean transferring;

    void stopSync(){
        AlertDialog dialog=syncDialog;
        syncDialog=null;
        if(dialog!=null && dialog.isShowing())dialog.dismiss();
        // A pause may arrive while the worker is still binding the socket.
        if(starting!=null){
            boolean interrupted=false;
            while(starting.isAlive()){
                try{starting.join();}catch(InterruptedException e){interrupted=true;}
            }
            if(interrupted)Thread.currentThread().interrupt();
            starting=null;
        }
        if(server!=null){server.close();server=null;}
    }
    void showSync(){
        if(launched||transferring||syncDialog!=null)return;
        ScrollView scroll=new ScrollView(this);
        LinearLayout box=new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(24),dp(12),dp(24),dp(8));
        scroll.addView(box);
        TextView summary=label(box,"正在读取存档…",15,PAPER,true);
        TextView links=label(box,"正在启动服务…",15,PAPER,false);
        links.setPadding(0,dp(10),0,dp(4));
        TextView usb=label(box,"插 USB 时 PC 脚本可自动直连",13,DIM,false);
        label(box,"6 位配对码（PIN）",14,DIM,false).setPadding(0,dp(12),0,0);
        TextView code=label(box,"······",34,AMBER,true);
        code.setLetterSpacing(.18f);
        label(box,"仅在可信网络使用。导入会先备份，再覆盖同名存档。",13,DIM,false);
        Button export=button(box,"导出存档 ZIP",false);
        Button restore=button(box,"导入存档 ZIP",false);
        AlertDialog dialog=new AlertDialog.Builder(this).setTitle("同步 PC 存档").setView(scroll)
            .setNegativeButton("关闭服务",null).create();
        syncDialog=dialog;
        dialog.setOnDismissListener(d->{if(syncDialog==dialog)stopSync();});
        dialog.show();
        export.setOnClickListener(v->{
            stopSync();
            startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("application/zip")
                .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE,"ACFA-savedata.zip"),EXPORT);
        });
        restore.setOnClickListener(v->{
            stopSync();
            startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*")
                .addCategory(Intent.CATEGORY_OPENABLE)
                .putExtra(Intent.EXTRA_MIME_TYPES,new String[]{"application/zip","application/x-zip-compressed","application/octet-stream"}),IMPORT);
        });
        Runnable refresh=()->{
            try{
                String text=SaveSync.summary(saves);
                runOnUiThread(()->{if(syncDialog==dialog)summary.setText(text);});
            }catch(IOException e){runOnUiThread(()->summary.setText("无法读取存档"));}
        };
        starting=new Thread(()->{
            try{
                SaveSync.SyncServer active=new SaveSync.SyncServer(saves,backups,refresh);
                server=active;
                String urls;
                try{urls=String.join("\n",active.urls());}catch(Exception e){urls="";}
                String address=urls.isEmpty()?"未检测到局域网地址":urls;
                runOnUiThread(()->{
                    if(syncDialog!=dialog)return;
                    code.setText(active.pin());
                    links.setText(address);
                    if(active.port()!=18765)usb.setText("默认端口被占用，请用上方地址连接");
                });
            }catch(Exception e){
                runOnUiThread(()->links.setText("服务启动失败，可使用离线 ZIP"));
            }
            refresh.run();
        },"ACFA-sync-start");
        starting.start();
    }
    void transfer(Uri uri,boolean exporting){
        transferring=true;
        enable(launch,false);enable(sync,false);
        new Thread(()->{
            try{
                int count;
                if(exporting){
                    try(OutputStream out=getContentResolver().openOutputStream(uri,"wt")){
                        if(out==null)throw new IOException("无法写入文件");
                        count=SaveSync.exportAllToZip(saves,out);
                    }
                }else{
                    try(InputStream in=getContentResolver().openInputStream(uri)){
                        if(in==null)throw new IOException("无法读取文件");
                        count=SaveSync.importFromZip(saves,backups,in);
                    }
                }
                runOnUiThread(()->report((exporting?"已导出 ":"已导入 ")+count+" 组存档"));
            }catch(Exception e){
                runOnUiThread(()->report("存档操作失败，请检查 ZIP 和存储空间。"));
            }finally{
                runOnUiThread(()->{
                    transferring=false;
                    enable(launch,data!=null&&!pending&&!launched);enable(sync,true);
                });
            }
        },"ACFA-save-zip").start();
    }
    @Override public void onPause(){stopSync();super.onPause();}
    @Override protected void onDestroy(){stopSync();super.onDestroy();}

    @Override public void onCreate(Bundle saved){
        super.onCreate(saved);
        saves=new File(getFilesDir(),"savedata");
        backups=new File(getFilesDir(),"savedata_backups");
        try{SaveSync.repairInterrupted(saves);}catch(IOException e){report("存档修复失败，请检查存储空间。");}
        ScrollView scroll=new ScrollView(this);
        scroll.setFillViewport(true);
        scroll.setBackground(new GradientDrawable(GradientDrawable.Orientation.TL_BR,new int[]{0xff38332e,0xff17191d,0xff0b1016}));
        LinearLayout content=new LinearLayout(this);
        content.setGravity(Gravity.CENTER);content.setPadding(dp(32),dp(18),dp(32),dp(18));
        scroll.addView(content,new ScrollView.LayoutParams(-1,-2));
        LinearLayout left=new LinearLayout(this),right=new LinearLayout(this);
        left.setOrientation(LinearLayout.VERTICAL);right.setOrientation(LinearLayout.VERTICAL);
        LinearLayout.LayoutParams half=new LinearLayout.LayoutParams(0,-2,1);
        content.addView(left,half);content.addView(right,new LinearLayout.LayoutParams(0,-2,1.02f));
        left.setPadding(0,0,dp(22),0);
        label(left,"BLJM55005     /     JP   01.02",11,AMBER,true).setLetterSpacing(.13f);
        TextView title=label(left,"ACFA",69,PAPER,true);
        title.setTypeface(Typeface.create("sans-serif-black",Typeface.ITALIC));title.setLetterSpacing(-.05f);
        label(left,"装甲核心  ·  for Answer",18,PAPER,true);
        label(left,"优化版 0.13    /    支持 60 FPS",12,DIM,false).setPadding(0,dp(18),0,0);
        label(left,"日版汉化    /    触屏与手柄",12,DIM,false).setPadding(0,dp(5),0,0);
        SharedPreferences prefs=getPreferences(0);
        if(!prefs.contains("scalePct")){
            prefs.edit().putInt("scalePct",prefs.getBoolean("fullHD",true)?150:100).apply();
        }
        targetFps=prefs.getInt("targetFps",60);
        label(left,"渲染分辨率",14,PAPER,true).setPadding(0,dp(16),0,dp(7));
        resolutionRow=new LinearLayout(this);
        resolutionRow.setOrientation(LinearLayout.HORIZONTAL);
        left.addView(resolutionRow,new LinearLayout.LayoutParams(-1,-2));
        showResolution();
        Button rate=button(left,"目标帧率    "+targetFps+" FPS",false);
        rate.setOnClickListener(v->{
            targetFps=targetFps==60?30:60;
            prefs.edit().putInt("targetFps",targetFps).apply();
            rate.setText("目标帧率    "+targetFps+" FPS");
        });
        CheckBox fps=new CheckBox(this);
        fps.setText("显示实时帧率");
        fps.setTextSize(13);fps.setTextColor(PAPER);
        fps.setButtonTintList(android.content.res.ColorStateList.valueOf(AMBER));
        fps.setChecked(getPreferences(0).getBoolean("showFPS",false));
        fps.setOnCheckedChangeListener((v,checked)->getPreferences(0).edit().putBoolean("showFPS",checked).apply());
        left.addView(fps);
        GradientDrawable panel=new GradientDrawable();panel.setCornerRadius(dp(15));panel.setColor(0xee1a222b);panel.setStroke(dp(1),0xff384452);
        right.setBackground(panel);right.setPadding(dp(20),dp(18),dp(20),dp(16));
        state=label(right,"",20,PAPER,true);
        info=label(right,"",13,DIM,false);info.setPadding(0,dp(8),0,dp(5));
        launch=button(right,"启动游戏",true);
        pick=button(right,"选择数据包",false);
        LinearLayout tools=new LinearLayout(this);
        right.addView(tools,new LinearLayout.LayoutParams(-1,-2));
        save=button(tools,"导出上次运行日志",false);
        sync=button(tools,"同步 PC 存档",false);
        for(Button b:new Button[]{save,sync}){
            LinearLayout.LayoutParams lp=new LinearLayout.LayoutParams(0,dp(48),1);
            lp.topMargin=dp(10);
            if(b==sync)lp.leftMargin=dp(6);
            b.setLayoutParams(lp);
            b.setPadding(dp(3),0,dp(3),0);
            b.setAutoSizeTextTypeUniformWithConfiguration(10,15,1,TypedValue.COMPLEX_UNIT_SP);
        }
        sync.setOnClickListener(v->showSync());
        setContentView(scroll);immersive(this);
        launch.setOnClickListener(v->{
            if(data==null||launched||transferring)return;
            stopSync();
            launched=true;enable(launch,false);
            startActivity(new Intent(this,GameActivity.class)
                .putExtra("scalePct",scalePct).putExtra("targetFps",targetFps)
                .putExtra("showFPS",fps.isChecked()).setData(data).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION));
        });
        pick.setOnClickListener(v->startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT).setType("*/*")
          .addCategory(Intent.CATEGORY_OPENABLE).addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION|Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
          .putExtra(Intent.EXTRA_LOCAL_ONLY,true)
          .putExtra(android.provider.DocumentsContract.EXTRA_INITIAL_URI,Uri.parse("content://com.android.externalstorage.documents/document/primary%3ADownload")),PICK));
        save.setOnClickListener(v->startActivityForResult(new Intent(Intent.ACTION_CREATE_DOCUMENT).setType("text/plain")
          .addCategory(Intent.CATEGORY_OPENABLE).putExtra(Intent.EXTRA_TITLE,"ACFA-Perf-log.txt"),LOG));
        update("请在本机存储中选择 "+Disc.NAME);
        String cached=getPreferences(0).getString("disc",null);
        if(cached!=null)check(Uri.parse(cached),false);
    }
    @Override public void onResume(){
        super.onResume();
        if(launched){
            launched=false;update(Disc.NAME+"     /     18.38 GB");
        }
        immersive(this);
    }
    @Override protected void onActivityResult(int req,int result,Intent i){
        super.onActivityResult(req,result,i);
        if(result!=RESULT_OK||i==null||i.getData()==null)return;
        if(req==PICK)check(i.getData(),true);
        if(req==EXPORT)transfer(i.getData(),true);
        if(req==IMPORT)new AlertDialog.Builder(this).setTitle("导入存档 ZIP")
            .setMessage("将自动备份并覆盖同名存档。确认导入？")
            .setNegativeButton("取消",null).setPositiveButton("导入",(d,w)->transfer(i.getData(),false)).show();
        if(req==LOG)new Thread(()->{
            try(InputStream in=new FileInputStream(Disc.log(this));OutputStream out=getContentResolver().openOutputStream(i.getData(),"wt")){
                byte[] temp=new byte[65536];
                for(int n;(n=in.read(temp))>0;)out.write(temp,0,n);
                runOnUiThread(()->report("运行日志已导出"));
            }catch(Exception e){runOnUiThread(()->report("写入失败，请检查存储空间。"));}
        }).start();
    }
}

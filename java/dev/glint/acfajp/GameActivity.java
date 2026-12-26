package dev.glint.acfajp;
import android.app.*;
import android.content.*;
import android.graphics.Color;
import android.os.*;
import android.provider.MediaStore;
import android.text.InputFilter;
import android.view.*;
import android.widget.*;
import java.util.Arrays;
import java.io.*;


public class GameActivity extends Activity implements SurfaceHolder.Callback {
    static native void nativePad(int bits,int lx,int ly,int rx,int ry,int lt,int rt);
    private static native void nativeSurface(Surface surface,int w,int h);
    private static native void nativeStart(String root,int fd,int scalePct,int targetFps) throws IOException;
    private static native void nativeQuit();
    private static native long nativeFlips();
    private static native void nativeMute(boolean mute);
    private static native void nativeFlush();
    private static native boolean nativeMarkLog();
    private static native boolean nativeWriteLog(int fd,long wallMs,int scalePct,int targetFps,int thermal);
    private static native String[] nativeDialog();
    private static native void nativeAnswer(int id,int result,String text);
    PadView pad;
    TextView loading,fpsText;
    long sampleTime,sampleShown;
    AlertDialog modal;
    int scalePct,targetFps;
    boolean started,ready,closing,loaded,resumed;
    int ticks;
    final Handler handler=new Handler(Looper.getMainLooper());

    @Override public void onCreate(Bundle saved){
        super.onCreate(saved);
        if(saved!=null){finish();return;}
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        FrameLayout layout=new FrameLayout(this);
        layout.setBackgroundColor(Color.BLACK);
        setContentView(layout);
        MainActivity.immersive(this);
        try{System.loadLibrary("acfa");loaded=true;}
        catch(Throwable error){failed(error);return;}
        SurfaceView screen=new SurfaceView(this);
        scalePct=getIntent().getIntExtra("scalePct",150);
        targetFps=getIntent().getIntExtra("targetFps",60);
        int width=(1280*scalePct+50)/100;
        int height=(720*scalePct+50)/100;
        screen.getHolder().setFixedSize(width,height);
        screen.getHolder().addCallback(this);
        layout.addView(screen,new FrameLayout.LayoutParams(-1,-1,Gravity.CENTER));
        layout.addOnLayoutChangeListener((v,l,t,r,b,ol,ot,or,ob)->{
            int w=Math.min(r-l,(b-t)*16/9), h=w*9/16;
            if(w>0 && (screen.getLayoutParams().width!=w || screen.getLayoutParams().height!=h))
                screen.setLayoutParams(new FrameLayout.LayoutParams(w,h,Gravity.CENTER));
        });
        loading=new TextView(this);
        loading.setText("ACFA    /    正在读取数据…");
        loading.setGravity(Gravity.CENTER);
        loading.setTextSize(17);loading.setTextColor(MainActivity.AMBER);
        layout.addView(loading,new FrameLayout.LayoutParams(-1,-1));
        pad=new PadView(this);
        pad.setLogCapture(this::captureLog);
        layout.addView(pad,new FrameLayout.LayoutParams(-1,-1));
        if(getIntent().getBooleanExtra("showFPS",false)){
            fpsText=new TextView(this);
            fpsText.setTextSize(12);
            fpsText.setTypeface(android.graphics.Typeface.MONOSPACE);
            fpsText.setTextColor(MainActivity.PAPER);
            fpsText.setBackgroundColor(0x99040a11);
            int u=Math.round(getResources().getDisplayMetrics().density);
            fpsText.setPadding(5*u,2*u,5*u,2*u);
            FrameLayout.LayoutParams corner=new FrameLayout.LayoutParams(-2,-2,Gravity.TOP|Gravity.START);
            corner.setMargins(u*5,u*4,0,0);
            layout.addView(fpsText,corner);
        }
    }
    private boolean capturing;
    private Toast notice;

    private void captureNotice(String message){
        if(notice!=null)notice.cancel();
        notice=Toast.makeText(this,message,Toast.LENGTH_SHORT);
        notice.show();
    }

    private void captureLog(){
        if(capturing||closing||isFinishing()||modal!=null)return;
        if(!ready){captureNotice("游戏正在启动，请稍后再试");return;}
        long when=System.currentTimeMillis();
        if(!nativeMarkLog()){captureNotice("无法采集日志，请稍后重试");return;}
        capturing=true;
        pad.setCapturing(true);
        try{
            new Thread(()->{
                String file=null;
                try{
                    android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_BACKGROUND);
                    file=saveCapture(when);
                }catch(IOException|RuntimeException error){
                    android.util.Log.w("ACFA","Capture could not be saved",error);
                }finally{
                    // Release the frozen tail even when MediaStore failed before opening.
                    nativeWriteLog(-1,0,scalePct,targetFps,-1);
                    String saved=file;
                    runOnUiThread(()->captureFinished(saved));
                }
            },"ACFA-save-log").start();
        }catch(RuntimeException|OutOfMemoryError error){
            nativeWriteLog(-1,0,scalePct,targetFps,-1);
            captureFinished(null);
        }
    }
    private void captureFinished(String file){
        capturing=false;
        if(closing||isFinishing())return;
        pad.setCapturing(false);
        captureNotice(file!=null?"已保存到 下载/ACFA\n"+file:"日志保存失败，请检查存储空间后重试");
    }
    private String saveCapture(long when) throws IOException {
        String stamp=new java.text.SimpleDateFormat("yyyyMMdd-HHmmss-SSS",java.util.Locale.ROOT)
                .format(new java.util.Date(when));
        String name="ACFA-"+stamp+".txt";
        ContentResolver resolver=getContentResolver();
        ContentValues values=new ContentValues();
        values.put(MediaStore.MediaColumns.DISPLAY_NAME,name);
        values.put(MediaStore.MediaColumns.MIME_TYPE,"text/plain");
        values.put(MediaStore.MediaColumns.RELATIVE_PATH,Environment.DIRECTORY_DOWNLOADS+"/ACFA/");
        values.put(MediaStore.MediaColumns.IS_PENDING,1);
        android.net.Uri item=resolver.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI,values);
        if(item==null)throw new IOException("Cannot create download");
        boolean published=false;
        try{
            int thermal=-1;
            try{thermal=getSystemService(PowerManager.class).getCurrentThermalStatus();}
            catch(RuntimeException unavailable){/* Optional system reading. */}
            try(ParcelFileDescriptor p=resolver.openFileDescriptor(item,"w")){
                if(p==null || !nativeWriteLog(p.getFd(),when,scalePct,targetFps,thermal))
                    throw new IOException("Cannot write capture");
            }
            values.clear();
            values.put(MediaStore.MediaColumns.IS_PENDING,0);
            if(resolver.update(item,values,null,null)!=1)throw new IOException("Cannot publish capture");
            published=true;
            return name;
        }finally{
            if(!published){
                try{resolver.delete(item,null,null);}catch(RuntimeException ignored){}
            }
        }
    }

    @Override public void surfaceCreated(SurfaceHolder h){}
    @Override public void surfaceChanged(SurfaceHolder h,int format,int w,int ht){
        nativeSurface(h.getSurface(),w,ht);
        if(started||closing)return;
        started=true;
        new Thread(()->{
            try(ParcelFileDescriptor p=Disc.open(this,getIntent().getData())){
                Disc.prepare(this);
                nativeStart(getFilesDir().getAbsolutePath(),p.getFd(),scalePct,targetFps);
                runOnUiThread(()->{
                    if(closing)return;
                    ready=true;loading.setText("ACFA    /    正在启动…");
                    handler.post(poll);
                });
            }catch(Throwable error){runOnUiThread(()->failed(error));}
        },"ACFA-launch").start();
    }
    @Override public void surfaceDestroyed(SurfaceHolder h){nativeSurface(null,0,0);}
    void failed(Throwable error){
        if(closing||isFinishing())return;
        try{
            File log=Disc.log(this);log.getParentFile().mkdirs();
            try(PrintWriter s=new PrintWriter(new FileOutputStream(log,true))){error.printStackTrace(s);}
        }catch(Exception ignored){}
        new AlertDialog.Builder(this).setTitle("启动失败").setMessage(error.toString())
          .setCancelable(false).setPositiveButton("返回",(d,i)->finish()).show();
    }
    final Runnable poll=new Runnable(){
        public void run(){
            if(closing||isFinishing())return;
            if(++ticks%10==0)nativeFlush();
            if(fpsText!=null && resumed){
                long now=SystemClock.elapsedRealtime();
                if(now-sampleTime>=2000){
                    long shown=nativeFlips();
                    if(sampleTime>0)
                        fpsText.setText(String.format(java.util.Locale.ROOT,"%.1f FPS",1000.0*(shown-sampleShown)/(now-sampleTime)));
                    sampleTime=now;
                    sampleShown=shown;
                }
            }
            if(loading.getVisibility()==View.VISIBLE){
                if(nativeFlips()>0)loading.setVisibility(View.GONE);
                else if(ticks==480)loading.setText("暂未显示画面，可按返回键退出并导出日志");
            }
            if(resumed){
                String[] d=nativeDialog();
                if(modal==null&&d!=null)showDialogForGame(d);
                else if(modal!=null&&!exitDialog&&d==null)modal.dismiss();
            }
            handler.postDelayed(this,120);
        }
    };
    void showDialogForGame(String[] v){
        pad.reset();
        int id=Integer.parseInt(v[0]);
        AlertDialog.Builder b=new AlertDialog.Builder(this);
        String kind=v[1];
        if("list".equals(kind)){
            b.setTitle(v[2]).setSingleChoiceItems(Arrays.copyOfRange(v,4,v.length),Integer.parseInt(v[3]),(d,i)->{
                nativeAnswer(id,i,null);d.dismiss();
            });
        }else if("edit".equals(kind)){
            EditText input=new EditText(this);
            input.setSingleLine(true);
            int limit=Integer.parseInt(v[3]);
            if(limit>0)input.setFilters(new InputFilter[]{new InputFilter.LengthFilter(limit)});
            input.setText(v[4]);input.selectAll();
            b.setTitle(v[2]).setView(input).setPositiveButton("确定",(d,i)->nativeAnswer(id,0,input.getText().toString()));
        }else{
            b.setMessage(v[2]).setPositiveButton("yes".equals(kind)?"是":"确定",(d,i)->nativeAnswer(id,0,null));
        }
        if(!"ok".equals(kind))b.setNegativeButton("yes".equals(kind)?"否":"取消",(d,i)->nativeAnswer(id,-1,null));
        b.setOnCancelListener(d->nativeAnswer(id,-1,null));
        modal=b.create();modal.setCanceledOnTouchOutside(false);
        modal.setOnDismissListener(d->{modal=null;MainActivity.immersive(this);});
        modal.show();
    }
    @Override public boolean dispatchKeyEvent(KeyEvent e){
        if(pad!=null&&modal==null&&pad.gameKey(e))return true;
        return super.dispatchKeyEvent(e);
    }
    @Override public boolean dispatchGenericMotionEvent(MotionEvent e){
        if(pad!=null&&modal==null&&pad.gameMotion(e))return true;
        return super.dispatchGenericMotionEvent(e);
    }
    // Android 11 and 12 require this callback. The manifest keeps it enabled on newer releases.
    @SuppressWarnings("deprecation")
    @Override public void onBackPressed(){
        if(closing||modal!=null)return;
        if(capturing){captureNotice("正在保存日志，保存完成后即可退出");return;}
        if(pad!=null)pad.reset();
        exitDialog=true;
        modal=new AlertDialog.Builder(this).setTitle("退出游戏？")
          .setMessage("未保存的进度将会丢失。请等待存档完成再退出。")
          .setNegativeButton("继续游戏",null).setPositiveButton("退出",(d,i)->{
              closing=true;
              if(ready){nativeMute(true);nativeQuit();handler.postDelayed(this::finish,1200);}
              else finish();
          }).create();
        modal.setOnDismissListener(d->{exitDialog=false;modal=null;MainActivity.immersive(this);});
        modal.show();
    }
    boolean exitDialog;
    @Override public void onPause(){
        resumed=false;sampleTime=0;
        if(pad!=null)pad.reset();
        if(loaded){nativeMute(true);nativeFlush();}
        super.onPause();
    }
    @Override public void onResume(){
        super.onResume();resumed=true;MainActivity.immersive(this);
        if(loaded)nativeMute(false);
    }
    @Override protected void onDestroy(){
        closing=true;
        handler.removeCallbacksAndMessages(null);
        if(modal!=null)modal.dismiss();
        if(loaded)nativeFlush();
        super.onDestroy();
        // Only this private :game process owns the translated game and its threads.
        android.os.Process.killProcess(android.os.Process.myPid());
    }
}

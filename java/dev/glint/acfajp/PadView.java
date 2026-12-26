package dev.glint.acfajp;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Insets;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.Typeface;
import android.hardware.input.InputManager;
import android.os.SystemClock;
import android.util.SparseIntArray;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowInsets;

/** Combines touch and physical controller input into one PS3 pad. */
final class PadView extends View implements InputManager.InputDeviceListener {
    private static final int SELECT=1, L3=2, R3=4, START=8, UP=16, RIGHT=32, DOWN=64, LEFT=128,
        L2=256, R2=512, L1=1024, R1=2048, TRIANGLE=4096, CIRCLE=8192, CROSS=16384, SQUARE=32768;
    private static final int STICK_L=-1, STICK_R=-2, DPAD=-3;
    private static final int INK=0x53051620, LINE=0x98e0f0fc, WHITE=0xe9f3f8fc, AMBER=0xfff6bf73;
    private static final int[] FACE={TRIANGLE,CIRCLE,CROSS,SQUARE};
    private static final int[] ARROWS={UP,RIGHT,DOWN,LEFT};
    private final Paint paint=new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path path=new Path();
    private final InputManager devices;
    // Pointer IDs stay stable when a second finger lifts and indices change.
    private final SparseIntArray pointers=new SparseIntArray();
    private boolean visible=true;
    private static final int CAPTURE_OFFSET=75;
    private Runnable captureLog;
    private boolean capturing;
    private long flashUntil, nextCapture;
    private float scale=1, insetX, insetY, w, h, mid, stickY;
    private int touch, digital, hat, lastDevice=-1;
    private int leftX=128,leftY=128,rightX=128,rightY=128,lt,rt;
    private int tx=128,ty=128,ux=128,uy=128;

    PadView(Context context) {
        super(context);
        devices=context.getSystemService(InputManager.class);
        paint.setTypeface(Typeface.create("sans-serif-medium",Typeface.NORMAL));
        paint.setTextAlign(Paint.Align.CENTER);
        paint.setStrokeJoin(Paint.Join.ROUND);
        paint.setStrokeCap(Paint.Cap.ROUND);
        setContentDescription("手柄操作区，轻触顶部眼睛图标隐藏或显示按键，右侧采集日志可保存最近半小时的记录");
    }

    void setLogCapture(Runnable action){
        captureLog=action;
        invalidate();
    }
    void setCapturing(boolean active){
        capturing=active;
        invalidate();
    }
    private void requestCapture(){
        long now=SystemClock.uptimeMillis();
        if(capturing||now<nextCapture)return;
        nextCapture=now+1200;
        flashUntil=now+280;
        invalidate();
        postInvalidateDelayed(300);
        captureLog.run();
    }

    @Override protected void onAttachedToWindow(){
        super.onAttachedToWindow();
        devices.registerInputDeviceListener(this,null);
    }
    @Override protected void onDetachedFromWindow(){
        devices.unregisterInputDeviceListener(this);
        super.onDetachedFromWindow();
    }
    @Override public void onInputDeviceAdded(int id){}
    @Override public void onInputDeviceChanged(int id){}
    @Override public void onInputDeviceRemoved(int id){
        if(id==lastDevice){clearController();send();}
    }
    @Override public WindowInsets onApplyWindowInsets(WindowInsets i){
        fit(getWidth(),getHeight(),i);
        return i;
    }
    @Override protected void onSizeChanged(int width,int height,int oldW,int oldH){
        fit(width,height,getRootWindowInsets());
        if(pointers.size()>0){clearTouch();send();}
    }
    private void fit(int width,int height,WindowInsets insets){
        Insets cut=insets==null?Insets.NONE:insets.getInsetsIgnoringVisibility(WindowInsets.Type.displayCutout());
        insetX=cut.left; insetY=cut.top;
        float widthPx=Math.max(1,width-cut.left-cut.right), heightPx=Math.max(1,height-cut.top-cut.bottom);
        scale=Math.min(widthPx/690f,heightPx/420f);
        w=widthPx/scale; h=heightPx/scale;
        stickY=h-83;
        mid=stickY-138;
        invalidate();
    }

    private Paint fill(int color){
        paint.setStyle(Paint.Style.FILL);
        paint.setColor(color);
        return paint;
    }
    private Paint line(int color,float size){
        paint.setStyle(Paint.Style.STROKE);
        paint.setColor(color);
        paint.setStrokeWidth(size);
        return paint;
    }
    private boolean held(int bit){return ((touch|digital|hat)&bit)!=0;}
    private void key(Canvas c,float x,float y,float halfWidth,float halfHeight,int bit,String label){
        boolean down=held(bit);
        float r=halfHeight*.65f;
        c.drawRoundRect(x-halfWidth,y-halfHeight,x+halfWidth,y+halfHeight,r,r,fill(down?0x957bf0d9:INK));
        c.drawRoundRect(x-halfWidth,y-halfHeight,x+halfWidth,y+halfHeight,r,r,line(down?AMBER:LINE,1.15f));
        paint.setTextSize(bit==START||bit==SELECT?10.5f:13);
        c.drawText(label,x,y-(paint.ascent()+paint.descent())*.5f,fill(down?0xff061923:WHITE));
    }
    private void stick(Canvas c,float x,float y,int sx,int sy){
        float dx=(sx-128)/128f,dy=(sy-128)/128f;
        float distance=Math.max(1f,(float)Math.hypot(dx,dy));
        boolean moving=dx!=0||dy!=0;
        c.drawCircle(x,y,54,fill(0x39061620));
        c.drawCircle(x,y,54,line(moving?AMBER:LINE,1.1f));
        c.drawCircle(x,y,38,line(0x42def7ff,.9f));
        for(int i=0;i<4;i++){
            c.drawLine(x,y-54,x,y-48,line(0xb37bf0d9,2));
            c.rotate(90,x,y);
        }
        x+=32*dx/distance; y+=32*dy/distance;
        c.drawCircle(x,y,22,fill(moving?0x9a297e7d:0x81122731));
        c.drawCircle(x,y,22,line(moving?AMBER:WHITE,1.4f));
        c.drawCircle(x,y,3,fill(AMBER));
    }
    private void face(Canvas c,int bit,float x,float y){
        boolean down=held(bit);
        c.drawCircle(x,y,20,fill(down?0x9c297e7d:INK));
        c.drawCircle(x,y,20,line(down?AMBER:LINE,1.1f));
        line(down?AMBER:WHITE,1.85f);
        if(bit==CIRCLE)c.drawCircle(x,y,8,paint);
        else if(bit==SQUARE)c.drawRect(x-7,y-7,x+7,y+7,paint);
        else if(bit==TRIANGLE){
            path.rewind();path.moveTo(x,y-9);path.lineTo(x+9,y+6);path.lineTo(x-9,y+6);path.close();
            c.drawPath(path,paint);
        }else{
            c.drawLine(x-6,y-6,x+6,y+6,paint);
            c.drawLine(x+6,y-6,x-6,y+6,paint);
        }
    }
    private void drawCapture(Canvas c,float x){
        boolean highlight=capturing||SystemClock.uptimeMillis()<flashUntil;
        c.drawRoundRect(x-39,11,x+39,35,12,12,fill(highlight?0xe2295457:0xa4061923));
        if(highlight)c.drawRoundRect(x-39,11,x+39,35,12,12,line(AMBER,1.1f));
        c.drawRoundRect(x-29,16.5f,x-18,29.5f,2,2,line(AMBER,1.2f));
        c.drawLine(x-26,21,x-21,21,paint);
        c.drawLine(x-26,25,x-23,25,paint);
        paint.setTextSize(10.5f);
        c.drawText(capturing?"采集中…":"采集日志",x+9,23-(paint.ascent()+paint.descent())*.5f,fill(WHITE));
    }
    @Override protected void onDraw(Canvas c){
        c.save();c.translate(insetX,insetY);c.scale(scale,scale);
        float x=w/2;
        if(captureLog!=null)drawCapture(c,x+CAPTURE_OFFSET);
        c.drawRoundRect(x-21,11,x+21,35,12,12,fill(0x7a061923));
        path.rewind();path.moveTo(x-10,23);path.quadTo(x,11,x+10,23);path.quadTo(x,35,x-10,23);path.close();
        c.drawPath(path,line(visible?WHITE:AMBER,1.4f));
        c.drawCircle(x,23,2.5f,fill(AMBER));
        if(!visible){c.drawLine(x-8,15,x+8,31,line(AMBER,1.7f));c.restore();return;}
        key(c,55,44,36,20,L1,"L1");key(c,139,44,36,20,L2,"L2");
        key(c,w-55,44,36,20,R1,"R1");key(c,w-139,44,36,20,R2,"R2");
        key(c,x-48,h-34,38,16,SELECT,"SELECT");key(c,x+48,h-34,38,16,START,"START");
        key(c,179,h-59,22,17,L3,"L3");key(c,w-179,h-59,22,17,R3,"R3");
        stick(c,84,stickY,pointers.indexOfValue(STICK_L)>=0?tx:leftX,pointers.indexOfValue(STICK_L)>=0?ty:leftY);
        stick(c,w-84,stickY,pointers.indexOfValue(STICK_R)>=0?ux:rightX,pointers.indexOfValue(STICK_R)>=0?uy:rightY);
        for(int i=0;i<4;i++){
            boolean down=held(ARROWS[i]);
            c.drawRoundRect(68,mid-55,100,mid-18,8,8,fill(down?0x9c297e7d:INK));
            c.drawRoundRect(68,mid-55,100,mid-18,8,8,line(down?AMBER:LINE,1.1f));
            path.rewind();path.moveTo(78,mid-34);path.lineTo(84,mid-40);path.lineTo(90,mid-34);
            c.drawPath(path,line(down?AMBER:WHITE,2));
            c.rotate(90,84,mid);
        }
        face(c,TRIANGLE,w-84,mid-40);face(c,CIRCLE,w-44,mid);
        face(c,CROSS,w-84,mid+40);face(c,SQUARE,w-124,mid);
        c.restore();
    }

    private int hit(float x,float y){
        float edge=Math.min(x,w-x);
        boolean left=x<w/2;
        if(Math.abs(y-44)<28&&edge>=10&&edge<184)
            return left?(edge<97?L1:L2):(edge<97?R1:R2);
        if(Math.abs(y-(h-34))<25&&Math.abs(x-w/2)<91)return left?SELECT:START;
        if(Math.abs(y-(h-59))<30&&Math.abs(edge-179)<30)return left?L3:R3;
        if(Math.hypot(edge-84,y-stickY)<66)return left?STICK_L:STICK_R;
        float dx=x-(left?84:w-84),dy=y-mid;
        if(Math.hypot(dx,dy)>66)return 0;
        if(left)return DPAD;
        if(Math.max(Math.abs(dx),Math.abs(dy))<10)return 0;
        return FACE[Math.abs(dx)>Math.abs(dy)?(dx>0?1:3):(dy>0?2:0)];
    }
    private static int direction(float x,float y){
        int bits=0;
        if(Math.abs(x)>.4142f*Math.abs(y))bits|=x<0?LEFT:RIGHT;
        if(Math.abs(y)>.4142f*Math.abs(x))bits|=y<0?UP:DOWN;
        return bits;
    }
    private static int axis(float value){
        return Math.max(0,Math.min(255,Math.round(128+128*value)));
    }
    @Override public boolean onTouchEvent(MotionEvent e){
        int action=e.getActionMasked(),index=e.getActionIndex();
        if(action==MotionEvent.ACTION_CANCEL){clearTouch();send();return true;}
        int id=e.getPointerId(index);
        if(action==MotionEvent.ACTION_DOWN||action==MotionEvent.ACTION_POINTER_DOWN){
            float x=(e.getX(index)-insetX)/scale,y=(e.getY(index)-insetY)/scale;
            // The capture finger never owns a game input, even if it slides over a key.
            if(captureLog!=null&&Math.abs(x-w/2-CAPTURE_OFFSET)<43&&Math.abs(y-23)<23){
                requestCapture();
                return true;
            }
            if(Math.abs(x-w/2)<32&&Math.abs(y-23)<23){
                visible=!visible;
                clearTouch();send();invalidate();return true;
            }
            if(!visible)return false;
            int role=hit(x,y);
            if(role!=0&&(role>0||pointers.indexOfValue(role)<0))pointers.put(id,role);
        }else if(action==MotionEvent.ACTION_UP||action==MotionEvent.ACTION_POINTER_UP)pointers.delete(id);
        touch=0;
        for(int i=0;i<e.getPointerCount();i++){
            int role=pointers.get(e.getPointerId(i));
            if(role==0)continue;
            float x=(e.getX(i)-insetX)/scale,y=(e.getY(i)-insetY)/scale;
            if(role==STICK_L||role==STICK_R){
                float dx=x-(role==STICK_L?84:w-84),dy=y-stickY;
                float r=(float)Math.hypot(dx,dy);
                float gain=r<4?0:Math.min(1,(r-4)/36)/r;
                if(role==STICK_L){tx=axis(dx*gain);ty=axis(dy*gain);}
                else{ux=axis(dx*gain);uy=axis(dy*gain);}
            }else if(role==DPAD){
                if(Math.hypot(x-84,y-mid)>9)touch|=direction(x-84,y-mid);
            }else{
                int now=hit(x,y);
                if(now>0)touch|=now;
            }
        }
        send();
        return true;
    }

    boolean gameKey(KeyEvent e){
        if(!(e.isFromSource(InputDevice.SOURCE_GAMEPAD)||e.isFromSource(InputDevice.SOURCE_JOYSTICK)||
             e.isFromSource(InputDevice.SOURCE_DPAD)))return false;
        int bit;
        switch(e.getKeyCode()){
            case KeyEvent.KEYCODE_BUTTON_A:bit=CROSS;break;
            case KeyEvent.KEYCODE_BUTTON_B:bit=CIRCLE;break;
            case KeyEvent.KEYCODE_BUTTON_X:bit=SQUARE;break;
            case KeyEvent.KEYCODE_BUTTON_Y:bit=TRIANGLE;break;
            case KeyEvent.KEYCODE_BUTTON_L1:bit=L1;break;
            case KeyEvent.KEYCODE_BUTTON_R1:bit=R1;break;
            case KeyEvent.KEYCODE_BUTTON_L2:bit=L2;break;
            case KeyEvent.KEYCODE_BUTTON_R2:bit=R2;break;
            case KeyEvent.KEYCODE_BUTTON_THUMBL:bit=L3;break;
            case KeyEvent.KEYCODE_BUTTON_THUMBR:bit=R3;break;
            case KeyEvent.KEYCODE_BUTTON_SELECT:bit=SELECT;break;
            case KeyEvent.KEYCODE_BUTTON_START:bit=START;break;
            case KeyEvent.KEYCODE_DPAD_UP:bit=UP;break;
            case KeyEvent.KEYCODE_DPAD_RIGHT:bit=RIGHT;break;
            case KeyEvent.KEYCODE_DPAD_DOWN:bit=DOWN;break;
            case KeyEvent.KEYCODE_DPAD_LEFT:bit=LEFT;break;
            default:return false;
        }
        lastDevice=e.getDeviceId();
        if(e.getAction()==KeyEvent.ACTION_DOWN&&!e.isCanceled())digital|=bit;
        else digital&=~bit;
        send();return true;
    }
    private static float stickAxis(MotionEvent e,int axis){
        InputDevice d=e.getDevice();
        InputDevice.MotionRange range=d==null?null:d.getMotionRange(axis,e.getSource());
        float dead=range==null?.09f:Math.max(.09f,Math.min(.45f,range.getFlat()));
        float value=e.getAxisValue(axis);
        return Math.copySign(Math.max(0,Math.abs(value)-dead)/(1-dead),value);
    }
    private static int trigger(MotionEvent e,int a,int b){
        return Math.max(0,Math.min(255,Math.round(255*Math.max(e.getAxisValue(a),e.getAxisValue(b)))));
    }
    boolean gameMotion(MotionEvent e){
        if(!e.isFromSource(InputDevice.SOURCE_JOYSTICK)||e.getActionMasked()!=MotionEvent.ACTION_MOVE)return false;
        lastDevice=e.getDeviceId();
        leftX=axis(stickAxis(e,MotionEvent.AXIS_X));leftY=axis(stickAxis(e,MotionEvent.AXIS_Y));
        InputDevice d=e.getDevice();
        boolean z=d==null||d.getMotionRange(MotionEvent.AXIS_RZ,e.getSource())!=null;
        rightX=axis(stickAxis(e,z?MotionEvent.AXIS_Z:MotionEvent.AXIS_RX));
        rightY=axis(stickAxis(e,z?MotionEvent.AXIS_RZ:MotionEvent.AXIS_RY));
        lt=trigger(e,MotionEvent.AXIS_LTRIGGER,MotionEvent.AXIS_BRAKE);
        rt=trigger(e,MotionEvent.AXIS_RTRIGGER,MotionEvent.AXIS_GAS);
        hat=direction(e.getAxisValue(MotionEvent.AXIS_HAT_X),e.getAxisValue(MotionEvent.AXIS_HAT_Y));
        if(lt>30)hat|=L2;
        if(rt>30)hat|=R2;
        send();return true;
    }
    private void send(){
        boolean l=pointers.indexOfValue(STICK_L)>=0,r=pointers.indexOfValue(STICK_R)>=0;
        GameActivity.nativePad(touch|digital|hat,l?tx:leftX,l?ty:leftY,r?ux:rightX,r?uy:rightY,
            (touch&L2)!=0||((digital&L2)!=0&&lt==0)?255:lt,
            (touch&R2)!=0||((digital&R2)!=0&&rt==0)?255:rt);
        if(visible)postInvalidateOnAnimation();
    }
    private void clearTouch(){pointers.clear();touch=0;tx=ty=ux=uy=128;}
    private void clearController(){lastDevice=-1;digital=hat=lt=rt=0;leftX=leftY=rightX=rightY=128;}
    void reset(){
        clearTouch();clearController();
        GameActivity.nativePad(-1,128,128,128,128,0,0);
        invalidate();
    }
}

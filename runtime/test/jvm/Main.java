import org.cocos2dx.lib.*;
public class Main {
  public static void main(String[] a) throws Exception {
    System.load(a[0]);
    Cocos2dxHelper.setApk(a[1]);
    long t0 = System.nanoTime();
    Cocos2dxRenderer.nativeInit(1280, 720, com.droidhang.ph.GameActivity.inst, new android.opengl.GLSurfaceView());
    for (int i = 0; i < 300; i++) {
      Cocos2dxRenderer.nativeRender();
      if (i == 150) Cocos2dxRenderer.nativeTouchesBegin(0, 640f, 360f);
      if (i == 152) Cocos2dxRenderer.nativeTouchesMove(new int[]{0}, new float[]{650f}, new float[]{365f});
      if (i == 155) Cocos2dxRenderer.nativeTouchesEnd(0, 650f, 365f);
    }
    Cocos2dxRenderer.nativeOnPause(); Cocos2dxRenderer.nativeOnResume();
    double ms = (System.nanoTime() - t0) / 1e6;
    System.out.println("[java] interval=" + Cocos2dxRenderer.interval + " helperCalls=" + Cocos2dxHelper.calls);
    System.out.printf("[java] 300 frames + init in %.0f ms%n", ms);
    System.out.println("[java] JVM test PASSED");
  }
}

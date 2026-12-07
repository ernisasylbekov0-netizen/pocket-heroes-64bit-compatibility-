package org.cocos2dx.lib;
import java.util.*;
public class Cocos2dxHelper {
  static Map<String, Object> prefs = new HashMap<>();
  public static int calls = 0;
  private static native void nativeSetApkPath(String p);
  private static native void nativeSetEditTextDialogResult(byte[] b);
  public static void setApk(String p) { nativeSetApkPath(p); }
  public static boolean getBoolForKey(String k, boolean d) { calls++; return (Boolean) prefs.getOrDefault(k, d); }
  public static void setBoolForKey(String k, boolean v) { calls++; prefs.put(k, v); }
  public static int getIntegerForKey(String k, int d) { calls++; return (Integer) prefs.getOrDefault(k, d); }
  public static void setIntegerForKey(String k, int v) { calls++; prefs.put(k, v); }
  public static String getStringForKey(String k, String d) { calls++; return (String) prefs.getOrDefault(k, d); }
  public static void setStringForKey(String k, String v) { calls++; prefs.put(k, v); }
  public static String getCocos2dxWritablePath() { return "/tmp/ph_data"; }
  public static String getDeviceModel() { return "TestPhone"; }
  public static void playBackgroundMusic(String p, boolean loop) { System.out.println("[java] playBackgroundMusic(" + p + ", loop=" + loop + ")"); }
  public static void preloadBackgroundMusic(String p) {}
  public static void preloadEffect(String p) {}
  public static void setBackgroundMusicVolume(float v) { System.out.println("[java] setBackgroundMusicVolume(" + v + ")"); }
  public static void setEffectsVolume(float v) { System.out.println("[java] setEffectsVolume(" + v + ")"); }
  public static void terminateProcess() { System.out.println("[java] terminateProcess() called!"); }

  public static void disableAccelerometer() {  }
  public static void enableAccelerometer() {  }
  public static void end() {  }
  public static float getBackgroundMusicVolume() { return 0f; }
  public static java.lang.String getCocos2dxPackageName() { return null; }
  public static java.lang.String getCurrentLanguage() { return null; }
  public static int getDPI() { return 0; }
  public static double getDoubleForKey(java.lang.String p0, double p1) { return 0; }
  public static float getEffectsVolume() { return 0f; }
  public static float getFloatForKey(java.lang.String p0, float p1) { return 0f; }
  public static boolean isBackgroundMusicPlaying() { return false; }
  public static void onPause() {  }
  public static void onResume() {  }
  public static void pauseAllEffects() {  }
  public static void pauseBackgroundMusic() {  }
  public static void pauseEffect(int p0) {  }
  public static int playEffect(java.lang.String p0, boolean p1) { return 0; }
  public static void resumeAllEffects() {  }
  public static void resumeBackgroundMusic() {  }
  public static void resumeEffect(int p0) {  }
  public static void rewindBackgroundMusic() {  }
  public static void setAccelerometerInterval(float p0) {  }
  public static void setDoubleForKey(java.lang.String p0, double p1) {  }
  public static void setEditTextDialogResult(java.lang.String p0) {  }
  public static void setFloatForKey(java.lang.String p0, float p1) {  }
  public static void stopAllEffects() {  }
  public static void stopBackgroundMusic() {  }
  public static void stopEffect(int p0) {  }
  public static void unloadEffect(java.lang.String p0) {  }
}

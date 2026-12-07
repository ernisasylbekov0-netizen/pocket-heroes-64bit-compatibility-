package com.umeng.analytics;
public class MobclickAgent {
  public static void onEvent(android.content.Context c, String a, String b) { System.out.println("[java] onEvent " + a + " / " + b); }
  public static void onResume(android.content.Context c, String a, String b) {}
  public static void onPause(android.content.Context c) { System.out.println("[java] MobclickAgent.onPause"); }
  public static void onResume(android.content.Context c) {}
  public static void openActivityDurationTrack(boolean b) { System.out.println("[java] openActivityDurationTrack(" + b + ")"); }
  public static void setWrapper(String a, String b) { System.out.println("[java] setWrapper(" + a + ", " + b + ")"); }
}

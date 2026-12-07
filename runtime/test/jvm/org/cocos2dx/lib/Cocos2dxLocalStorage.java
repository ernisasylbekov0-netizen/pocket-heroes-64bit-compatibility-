package org.cocos2dx.lib;
import java.util.*;
public class Cocos2dxLocalStorage {
  static Map<String,String> m = new HashMap<>();
  public static boolean init(String a, String b) { return true; }
  public static void destory() {}
  public static void setItem(String k, String v) { m.put(k, v); }
  public static String getItem(String k) { return m.get(k); }
  public static void removeItem(String k) { m.remove(k); }
}

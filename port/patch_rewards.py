"""Restore the free rewarded-video flow offline.
The ad SDKs are dead, so VideoAdManager (Java) is replaced by an offline
implementation: a video is 'ready' and 'watching' it completes at once through
the game's original callback (BEUtil.completedVideo -> nCompletedVideo).
Reward amounts and daily limits are still decided by the game's native code."""
import os, re, sys
root = sys.argv[1]
p = os.path.join(root, 'com/droidhang/game/ad/VideoAdManager.smali')
s = open(p).read()
def replace_method(src, header, body):
    m = re.search(r'^\.method ' + re.escape(header) + r'\n.*?^\.end method', src, re.S | re.M)
    assert m, header
    return src[:m.start()] + '.method ' + header + '\n' + body + '.end method' + src[m.end():]
s = replace_method(s, 'public static isAdReady()Z', '    .locals 1\n    const/4 v0, 0x1\n    return v0\n')
s = replace_method(s, 'public static playAd()V', '    .locals 0\n    invoke-static {}, Lcom/chardteezy/phport/OfflineVideo;->play()V\n    return-void\n')
open(p, 'w').write(s)

os.makedirs(os.path.join(root, 'com/chardteezy/phport'), exist_ok=True)
open(os.path.join(root, 'com/chardteezy/phport/OfflineVideo.smali'), 'w').write('''.class public Lcom/chardteezy/phport/OfflineVideo;
.super Ljava/lang/Object;
.implements Ljava/lang/Runnable;

# Offline replacement for rewarded video ads (Pocket Heroes arm64 port, chardteezy).

.field private final ctx:Landroid/content/Context;

.method public constructor <init>(Landroid/content/Context;)V
    .locals 0
    invoke-direct {p0}, Ljava/lang/Object;-><init>()V
    iput-object p1, p0, Lcom/chardteezy/phport/OfflineVideo;->ctx:Landroid/content/Context;
    return-void
.end method

.method public static play()V
    .locals 3
    invoke-static {}, Lorg/cocos2dx/lib/Cocos2dxActivity;->getContext()Landroid/content/Context;
    move-result-object v0
    instance-of v1, v0, Landroid/app/Activity;
    if-eqz v1, :no_toast
    move-object v1, v0
    check-cast v1, Landroid/app/Activity;
    new-instance v2, Lcom/chardteezy/phport/OfflineVideo;
    invoke-direct {v2, v0}, Lcom/chardteezy/phport/OfflineVideo;-><init>(Landroid/content/Context;)V
    invoke-virtual {v1, v2}, Landroid/app/Activity;->runOnUiThread(Ljava/lang/Runnable;)V
    :no_toast
    # the original completion path: queues BEUtil.nCompletedVideo() on the GL thread
    invoke-static {}, Lcom/hz/game/be/util/BEUtil;->completedVideo()V
    return-void
.end method

.method public run()V
    .locals 3
    iget-object v0, p0, Lcom/chardteezy/phport/OfflineVideo;->ctx:Landroid/content/Context;
    const-string v1, "Video ads are offline in this port - reward granted"
    const/4 v2, 0x0
    invoke-static {v0, v1, v2}, Landroid/widget/Toast;->makeText(Landroid/content/Context;Ljava/lang/CharSequence;I)Landroid/widget/Toast;
    move-result-object v0
    invoke-virtual {v0}, Landroid/widget/Toast;->show()V
    return-void
.end method
''')
print('rewarded-video offline patch applied')

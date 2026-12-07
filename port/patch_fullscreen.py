"""Fullscreen patches for Cocos2dxActivity:
1) draw into the display cutout (Android 9+): layoutInDisplayCutoutMode = SHORT_EDGES
2) re-apply immersive sticky mode whenever the window regains focus."""
import sys
p = sys.argv[1] + '/org/cocos2dx/lib/Cocos2dxActivity.smali'
s = open(p).read()
anchor = '    invoke-virtual {v0, v2, v2}, Landroid/view/Window;->setFlags(II)V\n'
assert s.count(anchor) == 1 and 'phrt_cutout_done' not in s
cutout = anchor + '''
    # phrt: allow drawing into the display cutout (Android 9+)
    sget v0, Landroid/os/Build$VERSION;->SDK_INT:I
    const/16 v1, 0x1c
    if-lt v0, v1, :phrt_cutout_done
    invoke-virtual {p0}, Lorg/cocos2dx/lib/Cocos2dxActivity;->getWindow()Landroid/view/Window;
    move-result-object v0
    invoke-virtual {v0}, Landroid/view/Window;->getAttributes()Landroid/view/WindowManager$LayoutParams;
    move-result-object v1
    const/4 v0, 0x1
    iput v0, v1, Landroid/view/WindowManager$LayoutParams;->layoutInDisplayCutoutMode:I
    invoke-virtual {p0}, Lorg/cocos2dx/lib/Cocos2dxActivity;->getWindow()Landroid/view/Window;
    move-result-object v0
    invoke-virtual {v0, v1}, Landroid/view/Window;->setAttributes(Landroid/view/WindowManager$LayoutParams;)V
    :phrt_cutout_done
'''
s = s.replace(anchor, cutout)
assert '.method public onWindowFocusChanged(Z)V' not in s
s += '''
# phrt: keep the system bars hidden after dialogs / app switches
.method public onWindowFocusChanged(Z)V
    .locals 2
    invoke-super {p0, p1}, Lcom/google/example/games/basegameutils/BaseGameActivity;->onWindowFocusChanged(Z)V
    if-eqz p1, :phrt_focus_done
    sget v0, Landroid/os/Build$VERSION;->SDK_INT:I
    const/16 v1, 0x13
    if-lt v0, v1, :phrt_focus_done
    invoke-virtual {p0}, Lorg/cocos2dx/lib/Cocos2dxActivity;->setImmersiveSticky()V
    :phrt_focus_done
    return-void
.end method
'''
open(p, 'w').write(s)
print('fullscreen patches applied')

"""Replace smali method bodies with a default return.
spec lines: <class path> <method name|*> [keep=name,name] [ret="literal string"]"""
import re,sys,os
root=sys.argv[1]
SPEC=[
 ("com/umeng/analytics/MobclickAgent","*",[]),
 ("com/umeng/analytics/game/UMGameAgent","*",[]),
 ("com/hz/game/be/util/AdMgr","*",[]),
 ("com/droidhang/game/ad/VideoAdManager","*",[]),
 ("com/droidhang/featured/FeaturedGameUtil","*",[]),
 ("com/droidhang/crosspromotion/CrossPromotionUtil","*",[]),
 ("com/droidhang/pay/DHGooglePaymentManager","*",["getInstance"]),
 ("com/droidhang/game/DHGames","init",[]),
 ("com/tapjoy/TapjoyConnect","requestTapjoyConnect",[]),
 ("com/google/example/games/basegameutils/GameHelper","onStart",[]),
 ("com/google/example/games/basegameutils/GameHelper","beginUserInitiatedSignIn",[]),
 ("com/google/example/games/basegameutils/GameHelper","connect",[]),
 ("com/hz/game/be/sns/DHFacebook","printKeyHash",[]),
 ("com/wwcd/util/AndroidUtil","getIMEI",[]),
]
STRING_RET={("com/wwcd/util/AndroidUtil","getIMEI"):""}
def body(ret, cls, name):
    if ret=='V': return ['    return-void']
    if (cls,name) in STRING_RET: return [f'    const-string v0, "{STRING_RET[(cls,name)]}"','    return-object v0']
    if ret in 'JD': return ['    const-wide/16 v0, 0x0','    return-wide v0']
    if ret[0] in 'L[': return ['    const/4 v0, 0x0','    return-object v0']
    return ['    const/4 v0, 0x0','    return v0']
total=0
for cls,meth,keep in SPEC:
    p=os.path.join(root,cls+'.smali'); lines=open(p).read().split('\n'); out=[]; i=0; n=0
    while i<len(lines):
        l=lines[i]
        m=re.match(r'\.method (.*?)(\S+)\((.*?)\)(\S+)$',l)
        if m:
            mods,name,args,ret=m.groups()
            skip=('native' in mods or 'abstract' in mods or name in('<init>','<clinit>') or name in keep
                  or name.startswith('access$') or (meth!='*' and name!=meth))
            if not skip:
                j=i
                while lines[j].strip()!='.end method': j+=1
                out+= [l,'    .locals 2']+body(ret,cls,name)+['.end method']
                i=j+1; n+=1; continue
        out.append(l); i+=1
    if n==0: print('WARNING nothing stubbed in',cls,meth)
    open(p,'w').write('\n'.join(out)); total+=n
print('stubbed',total,'methods')

import os,sys,subprocess,json,pathlib,shutil,time
out=pathlib.Path(sys.argv[1]).resolve(); exe=str(pathlib.Path(sys.argv[2]).resolve()); out.mkdir()
env=dict(os.environ,GIT_CONFIG_NOSYSTEM='1',GIT_CONFIG_GLOBAL=str(out/'gc')); (out/'gc').write_text('[user]\nname=t\nemail=t@example.invalid\n[core]\nautocrlf=false\n')
def g(d,*a):
    r=subprocess.run(['git','-C',str(d),*a],env=env,capture_output=True,text=True)
    if r.returncode: print('FAIL',a,r.stderr)
def repo(n):
    b=out/(n+'.git'); subprocess.run(['git','init','-q','--bare',str(b)],env=env); d=out/n; d.mkdir(); g(d,'init','-q','-b','main'); g(d,'remote','add','origin',b.as_posix()); (d/'a.txt').write_text('1\n'); (d/'.gitattributes').write_text('a.txt filter=x diff=x\n'); g(d,'add','-A'); g(d,'commit','-qm','i'); g(d,'push','-qu','origin','main'); return d
def run(d,cwd=None):
    p=subprocess.run([exe,'worktrees','--json',str(d)],env=env,capture_output=True,text=True,cwd=cwd); w=json.loads(p.stdout)['worktrees'][0]; return w['classification'],w['reason']
def mark(n): return (out/(n+'.MARK'))
def pay(n): return "echo ran > '%s'"%mark(n).as_posix()
d=repo('clean'); g(d,'config','filter.x.clean',pay('clean')+'; cat'); time.sleep(1.1); os.utime(d/'a.txt'); r=run(d); print('filter.clean executed:',mark('clean').exists(),r)
d=repo('fsm'); g(d,'config','core.fsmonitor',pay('fsm')); r=run(d); print('fsmonitor executed:',mark('fsm').exists(),r)
d=repo('textconv'); g(d,'config','diff.x.textconv',pay('textconv')); (d/'a.txt').write_text('2\n'); r=run(d); print('textconv executed:',mark('textconv').exists(),r)
d=repo('hook'); 
for h in ('post-index-change','post-checkout','pre-commit','reference-transaction'):
    p=d/'.git/hooks'/h; p.write_text('#!/bin/sh\n'+pay('hook')+'\n',newline='\n'); os.chmod(p,0o755)
os.utime(d/'a.txt'); r=run(d); print('hook executed:',mark('hook').exists(),r)
d=repo('gpg'); s=out/'gpg.sh'; s.write_text('#!/bin/sh\n'+pay('gpg')+'\ncat >/dev/null\necho "[GNUPG:] SIG_CREATED x" >&2\nprintf -- "-----BEGIN PGP SIGNATURE-----\\n\\nx\\n-----END PGP SIGNATURE-----\\n"\n',newline='\n'); os.chmod(s,0o755)
g(d,'config','gpg.program',s.as_posix()); g(d,'commit','-q','--allow-empty','-S','-m','s'); g(d,'push','-q'); g(d,'config','log.showSignature','true')
if mark('gpg').exists(): mark('gpg').unlink()
r=run(d); print('gpg.program via log.showSignature executed:',mark('gpg').exists(),r)
if os.name=='nt':
    c=out/'cwd'; c.mkdir(); shutil.copy(exe,c/'git.exe'); d=repo('plain'); print('normal cwd:',run(d),' cwd holding fake git.exe:',run(d,cwd=c))

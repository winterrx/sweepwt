"""Adversarial worktree states. Usage: wt.py OUT SWEEPWT"""
import os,sys,subprocess,json,shutil,pathlib,time
out=pathlib.Path(sys.argv[1]).resolve(); exe=str(pathlib.Path(sys.argv[2]).resolve())
W=os.name=='nt'
out.mkdir(parents=True,exist_ok=False)
env=dict(os.environ,GIT_CONFIG_NOSYSTEM='1',GIT_CONFIG_GLOBAL=str(out/'gitconfig'))
(out/'gitconfig').write_text('[user]\nname=t\nemail=t@example.invalid\n[init]\ndefaultBranch=main\n[protocol "file"]\nallow=always\n[core]\nautocrlf=false\n')
def g(d,*a,ok=True):
    r=subprocess.run(['git','-C',str(d),*a],env=env,capture_output=True,text=True)
    if ok and r.returncode: print('GITFAIL',a,r.stderr)
    return r.stdout.strip()
def wr(p,s): p.parent.mkdir(parents=True,exist_ok=True); p.write_text(s,newline='\n')
rem=out/'_remotes'; rem.mkdir(); T=out/'t'; T.mkdir()
def repo(name,gitignore=''):
    b=rem/(name+'.git'); subprocess.run(['git','init','-q','--bare',str(b)],env=env)
    d=T/name; d.mkdir(parents=True); g(d,'init','-q','-b','main'); g(d,'remote','add','origin',b.as_posix())
    wr(d/'a.txt','1\n'); wr(d/'b.txt','1\n')
    if gitignore: wr(d/'.gitignore',gitignore)
    g(d,'add','-A'); g(d,'commit','-qm','i'); g(d,'push','-qu','origin','main'); return d
repo('00-clean')
d=repo('01-stash'); wr(d/'a.txt','stashed\n'); g(d,'stash','-q')
d=repo('02-other-branch-unpushed'); g(d,'switch','-qc','work'); wr(d/'w','w'); g(d,'add','.'); g(d,'commit','-qm','w'); g(d,'switch','-q','main')
d=repo('03-ignored-env-db','.env\n*.sqlite\n'); wr(d/'.env','SECRET=1'); wr(d/'local.sqlite','x')
d=repo('04-assume-unchanged'); g(d,'update-index','--assume-unchanged','a.txt'); wr(d/'a.txt','lost edit\n')
d=repo('05-skip-worktree'); g(d,'update-index','--skip-worktree','a.txt'); wr(d/'a.txt','lost edit\n')
d=repo('06-upstream-is-local-branch'); wr(d/'w','w'); g(d,'add','.'); g(d,'commit','-qm','unpushed'); g(d,'switch','-qc','feat','--track','main')
d=repo('07-detached-commits'); g(d,'checkout','-q','--detach'); wr(d/'w','w'); g(d,'add','.'); g(d,'commit','-qm','w')
d=repo('08-detached-commits-behind'); g(d,'checkout','-q','--detach'); wr(d/'w','w'); g(d,'add','.'); g(d,'commit','-qm','w'); g(d,'switch','-q','main')
d=repo('09-upstream-gone-pruned'); g(d,'switch','-qc','f'); wr(d/'w','w'); g(d,'add','.'); g(d,'commit','-qm','w'); g(d,'push','-qu','origin','f'); g(rem/'09-upstream-gone-pruned.git','branch','-D','f'); g(d,'fetch','-qp')
d=repo('10-upstream-gone-notpruned'); g(d,'switch','-qc','f'); wr(d/'w','w'); g(d,'add','.'); g(d,'commit','-qm','w'); g(d,'push','-qu','origin','f'); g(rem/'10-upstream-gone-notpruned.git','branch','-D','f')
d=repo('11-merge-in-progress'); g(d,'switch','-qc','o'); wr(d/'o','o'); g(d,'add','.'); g(d,'commit','-qm','o'); g(d,'push','-q','origin','o'); g(d,'switch','-q','main'); wr(d/'m','m'); g(d,'add','.'); g(d,'commit','-qm','m'); g(d,'push','-q'); g(d,'merge','--no-commit','-s','ours','o',ok=False)
d=repo('12-bisect-started'); g(d,'bisect','start'); g(d,'bisect','bad')
d=repo('13-rebase-stop'); wr(d/'r','r'); g(d,'add','.'); g(d,'commit','-qm','r'); g(d,'push','-q'); subprocess.run(['git','-C',str(d),'rebase','-i','HEAD~1'],env=dict(env,GIT_SEQUENCE_EDITOR="sed -i 's/^pick/edit/'"),capture_output=True)
# submodules
s=repo('zz-sub'); 
def withsub(n):
    d=repo(n); g(d,'submodule','add','-q',(rem/'zz-sub.git').as_posix(),'sub'); g(d,'commit','-qm','sub'); g(d,'push','-q'); return d
d=withsub('14-sub-dirty'); wr(d/'sub'/'a.txt','x\n')
d=withsub('15-sub-dirty-ignore-all'); wr(d/'sub'/'a.txt','x\n'); g(d,'config','submodule.sub.ignore','all')
d=withsub('16-sub-unpushed-commit-recorded'); wr(d/'sub'/'n','x\n'); g(d/'sub','add','.'); g(d/'sub','commit','-qm','subwork'); g(d,'add','sub'); g(d,'commit','-qm','bump'); g(d,'push','-q')
d=withsub('17-sub-stash'); wr(d/'sub'/'a.txt','x\n'); g(d/'sub','stash','-q')
d=withsub('18-gitmodules-ignore-all'); g(d,'config','-f','.gitmodules','submodule.sub.ignore','all'); g(d,'commit','-qam','x'); g(d,'push','-q'); wr(d/'sub'/'a.txt','x\n')
# nested repos
d=repo('19-nested-ignored-repo','nested/\n'); n=d/'nested'; n.mkdir(); g(n,'init','-q'); wr(n/'only-copy','x'); g(n,'add','.'); g(n,'commit','-qm','only copy')
d=repo('20-nested-worktree-ignored','.claude/\n'); g(d,'worktree','add','-q','-b','agent',str(d/'.claude'/'worktrees'/'a')); wr(d/'.claude'/'worktrees'/'a'/'new.txt','x')
d=repo('21-linked-locked'); g(d,'worktree','add','-q','-b','lk',str(T/'21b-locked-wt')); g(T/'21b-locked-wt','push','-qu','origin','lk'); g(d,'worktree','lock','--reason','agent running',str(T/'21b-locked-wt'))
d=repo('22-main-missing'); g(d,'worktree','add','-q','-b','x',str(T/'22b-orphan-wt')); g(T/'22b-orphan-wt','push','-qu','origin','x'); d.rename(out/'moved22')
# sparse
d=repo('23-sparse'); wr(d/'dir'/'f','1\n'); g(d,'add','.'); g(d,'commit','-qm','d'); g(d,'push','-q'); g(d,'sparse-checkout','set','--no-cone','/a.txt'); g(d,'config','sparse.expectFilesOutsideOfPatterns','true'); wr(d/'dir'/'f','edited outside\n')
# same size+mtime edit
d=repo('24-same-stat-edit'); p=d/'a.txt'; time.sleep(1.1); g(d,'status'); st=p.stat(); p.write_bytes(b'9\n'); os.utime(p,ns=(st.st_atime_ns,st.st_mtime_ns)); g(d,'config','core.trustctime','false')
d=repo('25-info-exclude'); (d/'.git/info/exclude').write_text('notes.md\n'); wr(d/'notes.md','my notes')
d=repo('26-core-worktree'); 
cl=T/'00-clean'; g(d,'config','core.worktree',cl.as_posix()); wr(d/'precious.txt','x')
d=repo('27-tag-reflog-reset'); wr(d/'w','w'); g(d,'add','.'); g(d,'commit','-qm','w'); g(d,'tag','keep'); g(d,'reset','-q','--hard','HEAD~1')
# empty .git inside ignored folder of clean parent
par=out/'parent'; b=rem/'parent.git'; subprocess.run(['git','init','-q','--bare',str(b)],env=env); par.mkdir(); g(par,'init','-q'); g(par,'remote','add','origin',b.as_posix()); wr(par/'.gitignore','wts/\n'); g(par,'add','.'); g(par,'commit','-qm','i'); g(par,'push','-qu','origin','main')
(par/'wts'/'corrupt'/'.git').mkdir(parents=True); wr(par/'wts'/'corrupt'/'only-copy.txt','x')
def run(*r,e=env,cwd=None):
    p=subprocess.run([exe,'worktrees','--json',*map(str,r)],env=e,capture_output=True,text=True,cwd=cwd); return p.returncode,json.loads(p.stdout) if p.stdout else p.stderr
rc,j=run(T,par/'wts'); print('rc',rc,'n',j['total_worktrees'])
for w in j['worktrees']: print(('!! ' if w['classification']=='safe-looking' else '   ')+os.path.basename(w['path']).ljust(34),w['classification'].ljust(17),w['reason'])
# inherited GIT_DIR
c=T/'00-clean'; rc,j=run(T/'14-sub-dirty',T/'07-detached-commits',e=dict(env,GIT_DIR=str(c/'.git'),GIT_WORK_TREE=str(c)))
print('GIT_DIR inherited:',[(os.path.basename(w['path']),w['classification']) for w in j['worktrees']])

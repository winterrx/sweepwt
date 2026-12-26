import os,sys,subprocess,json,pathlib,shutil
out=pathlib.Path(sys.argv[1]).resolve(); exe=str(pathlib.Path(sys.argv[2]).resolve()); out.mkdir(); W=os.name=='nt'
def wr(p,b): p.parent.mkdir(parents=True,exist_ok=True); p.write_bytes(b if isinstance(b,bytes) else b.encode())
def scan(*r,x=()):
    p=subprocess.run([exe,'scan','--json',*x,*map(str,r)],capture_output=True,text=True,encoding='utf8'); return p.returncode,json.loads(p.stdout)
def show(t,j): print(t,'| files',j['scanned_files'],'logical',j['scanned_logical_bytes'],'alloc',j['scanned_allocated_bytes'],'reclaim',j['reclaimable_allocated_bytes'],'vanished',j['vanished'],'denied',j['access_denied_count'],'links',j['skipped_links'],[(os.path.basename(os.path.dirname(a['path']))+'/'+os.path.basename(a['path']),a['kind'],a['allocated_bytes'],a['hardlinks_deduped']) for a in j['artifacts']])
K=b'x'*100000
a=out/'handwritten'; wr(a/'package.json','{}'); wr(a/'build'/'webpack.config.js','source'); wr(a/'dist'/'main.c','source'); wr(a/'Cargo.toml',''); wr(a/'target'/'src'/'lib.rs','source')
q=lambda *c:subprocess.run(['git','-C',str(a),'-c','user.name=t','-c','user.email=t@example.invalid',*c],capture_output=True)
q('init','-q');q('add','-f','-A');q('commit','-qm','i'); print('tracked:',q('ls-files').stdout.split())
show('handwritten+tracked',scan(a)[1])
b=out/'repo-in-target'; wr(b/'Cargo.toml',''); wr(b/'target'/'wt'/'.git'/'HEAD','x'); wr(b/'target'/'wt'/'only.txt',K); show('git repo inside target',scan(b)[1])
s=out/'ext-store'; wr(s/'blob',K); p=out/'pnpm'; wr(p/'package.json','{}'); (p/'node_modules').mkdir(); os.link(s/'blob',p/'node_modules'/'blob'); show('hard link, store outside root',scan(p)[1])
c=out/'dup'; wr(c/'package.json','{}'); wr(c/'node_modules'/'f',K); show('one root',scan(c)[1]); show('same root twice',scan(c,c)[1])
rc,j=scan(out,x=('--timeout-s','0')); print('rc full',rc,j['timed_out'])
if W:
    d=out/'dots'; wr(d/'x'/'f',K); e='\\\\?\\'+str(d); os.mkdir(e+'\\x.'); open(e+'\\x.\\g','wb').write(b'g'*300000); open(e+'\\nul','wb').close(); os.mkdir(e+'\\y '); open(e+'\\y \\h','wb').write(b'g'*300000); show('trailing dot/space dirs (true logical 700000)',scan(d)[1]); shutil.rmtree(e)
    d=out/'comp'; wr(d/'c'/'f',b'a'*4_000_000); subprocess.run(['compact','/c',str(d/'c'/'f')],capture_output=True); show('NTFS LZNT1 4MB',scan(d)[1]); print(subprocess.run(['compact',str(d/'c'/'f')],capture_output=True,text=True,errors='replace').stdout.split('\n')[3:5])
    d=out/'wof'; wr(d/'f',b'a'*4_000_000); subprocess.run(['compact','/c','/exe:xpress4k',str(d/'f')],capture_output=True); show('WOF 4MB',scan(d)[1]); print(subprocess.run(['compact',str(d/'f')],capture_output=True,text=True,errors='replace').stdout.split('\n')[3:5])
    d=out/'sparse'; f=d/'f'; wr(f,b'H'); subprocess.run(['fsutil','sparse','setflag',str(f)],capture_output=True); h=open(f,'r+b'); h.truncate(50_000_000); h.close(); show('sparse 50MB',scan(d)[1])
    d=out/'stale'; wr(d/'a'/'f',b'1'); (d/'b').mkdir(); os.link(d/'a'/'f',d/'b'/'f'); open(d/'a'/'f','ab').write(b'z'*5_000_000); show('stale hard link: whole',scan(d)[1]); show('stale hard link: only b (true 5000001)',scan(d/'b')[1])
    d=out/'jn'; wr(d/'real'/'repo'/'.git'/'HEAD','x'); (d/'root').mkdir(); subprocess.run(['cmd','/c','mklink','/J',str(d/'root'/'j'),str(d/'real')],capture_output=True); subprocess.run(['cmd','/c','mklink','/J',str(d/'root'/'loop'),str(d/'root')],capture_output=True)
    show('junction scan',scan(d/'root')[1]); pr=subprocess.run([exe,'worktrees','--json','--timeout-s','20',str(d/'root')],capture_output=True,text=True,encoding='utf8'); j=json.loads(pr.stdout); print('worktrees through junction: rc',pr.returncode,'timed_out',j['timed_out'],'n',j['total_worktrees'],[w['path'][-60:] for w in j['worktrees'][:3]])

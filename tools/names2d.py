"""names2d.py LOG [FRAME]: the lines of FEPOR_2D_LOG with names in place of checksums. Scripts: tools/qb.py extract."""
import re,sys,glob,importlib.util
sys.argv,args=[sys.argv[0],'none'],sys.argv[1:]
spec=importlib.util.spec_from_file_location('qb','tools/qb.py'); qb=importlib.util.module_from_spec(spec); spec.loader.exec_module(qb)
t=qb.names(glob.glob(args[2]+'/*.qb') if len(args)>2 else [])
for l in open(args[0],errors='replace'):
    if l.startswith('2d: ') and (len(args)<2 or l.split()[1]==args[1]):
        a,_,b=l.rstrip().rpartition('|'); print(a[4:]+'|'+re.sub(r'\b[0-9a-f]{8}\b',lambda m:t.get(int(m[0],16),m[0]),b))

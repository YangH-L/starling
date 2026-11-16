"""Offline pytest guard; no API clients and no env-file loading."""
import os,sys
def guard(event,args):
 if event=='open' and args and isinstance(args[0],(str,bytes,os.PathLike)):
  p=os.fsdecode(args[0])
  if '.starling.env' in p and os.path.realpath(p)=='/home/vm/.starling.env':
   raise PermissionError('forbidden private env file')
 if event=='sqlite3.connect' and args and '/pi_data/golden' in str(args[0]):
  raise PermissionError('golden SQLite direct open forbidden')
sys.addaudithook(guard)

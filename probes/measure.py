from pathlib import Path
import struct,collections,json,math,sys
def get(id,file):
 return (Path(id)/file).read_bytes()
def atlas(id,name='terrain-diffuse.satl'):
 d=get(id,name)
 _,_,res,_,fmt,n=struct.unpack_from('<6I',d)
 i=24;paths=[]
 for k in range(n):
  l=struct.unpack_from('<I',d,i)[0];i+=4
  paths.append(d[i:i+l].decode());i+=l
 stride=(len(d)-i)//n
 assert stride==21872 and fmt==1 and i+stride*n==len(d)
 return {k:d[i+j*stride:i+j*stride+stride]for j,k in enumerate(paths)}
def rgb(s):
 a=bytearray()
 for i in range(8,len(s),16):a.extend(s[i:i+8])
 return a
if __name__=='__main__':
 old=atlas('actual')
 for id in sys.argv[1:] or ['defaulttest','color']:
  new=atlas(id)
  print(id, 'diffuse paths same',list(old)==list(new),'normal identical',get(id,'terrain-normal.satl')==get('actual','terrain-normal.satl'),'geo identical',get(id,'world.svt')==get('actual','world.svt'),'STHF identical',get(id,'terrain.sthf')==get('actual','terrain.sthf'))
  print("changed diffuse BC3",[(k,rgb(b)!=rgb(new[k]))for k,b in old.items()if new[k]!=b])
  prev=get('actual','coarse.bin');post=get(id,'coarse.bin')
  assert len(prev)==len(post) and prev[3::4]==post[3::4]
  pages=0;values=collections.Counter();signed=[0]*3
  for i in range(0,len(prev),1156):
   if prev[i:i+1156]==post[i:i+1156]:continue
   pages+=1
   for j in range(i,i+1156,4):
    if prev[j:j+3]==post[j:j+3]:continue
    shift=[post[j+x]-prev[j+x] for x in range(3)]
    for x in range(3):signed[x]+=shift[x]
    values[max(map(abs,shift))]+=1
  print("coarse pages changed",pages,"texels",values.total(),"of",len(prev)//4,"max",max(values,default=0),"max-channel>=8",sum(n for v,n in values.items() if v>=8),"mean signed RGB per changed", [round(k/max(1,values.total()),3) for k in signed])

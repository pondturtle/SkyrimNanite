"""Prepare the two local snippets in a new scratch folder under the probe kit."""
import pathlib,subprocess,sys
root=pathlib.Path(__file__).resolve().parent
repo=root.parent
src='src/pipeline/snan_cook_world.cpp'
rev='138e566872c762fb2740118903ed395a3e9c7f2f'
scratch=root/'fixture-inputs'
scratch.mkdir()
checkout=pathlib.Path(sys.argv[1]).resolve() if len(sys.argv)>1 else repo
old=subprocess.check_output(['git','-C',str(checkout),'show',rev+':'+src]).decode('utf8').replace('\r\n','\n')
(scratch/src).parent.mkdir(parents=True)
(scratch/src).write_text(old,encoding='utf8',newline='\n')
subprocess.run(['git','apply','--no-index','--directory=probes/fixture-inputs','--whitespace=error-all',str(root/'ground-noise.patch')],cwd=repo,check=True)
assert 'sourcePaths.append_range(samplePaths)' in (scratch/src).read_text('utf8')
for name,text in [('base',old),('fixed',(scratch/src).read_text('utf8'))]:
    a=text.index('        if (groundNoise)')
    b=text.index('        if (groundNoise) sideTimer.Mark',a)
    (scratch/(name+'.inl')).write_text(text[a:b],encoding='utf8',newline='\n')

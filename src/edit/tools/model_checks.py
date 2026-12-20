"""Synthetic mesh and two-clip timeline for editor tests."""
import base64, json, struct


def fixture(animated):
    data = bytearray()
    views, accessors = [], []
    def accessor(values, t, *limits):
        n = 3 if t=="VEC3" else 1
        views.append(dict(buffer=0,byteOffset=len(data),byteLength=len(values)*4))
        data.extend(struct.pack("<"+"f"*len(values),*values))
        a = dict(bufferView=len(views)-1,componentType=5126,count=len(values)//n,type=t)
        if limits: a.update(min=limits[0],max=limits[1])
        accessors.append(a)
        return len(accessors)-1
    points = accessor([-.5,-.5,0, .5,-.5,0, 0,.5,0],"VEC3",[-.5,-.5,0],[.5,.5,0])
    doc = dict(asset={"version":"2.0"}, scene=0,scenes=[{"nodes":[0]}],nodes=[{"mesh":0}],
               materials=[{"doubleSided":True}],
               meshes=[{"primitives":[{"attributes":{"POSITION":points},"material":0}]}])
    if animated:
        doc["animations"]=[]
        times = accessor([0,.5,1],"SCALAR",[0],[1])
        for axis, name in [(0,"Across"),(1,"Rise")]:
            xyz = [0.]*9
            xyz[axis],xyz[axis+6] = -.4,.4
            values = accessor(xyz,"VEC3")
            doc["animations"].append(dict(name=name,samplers=[dict(input=times,output=values)],
                    channels=[{"sampler":0,"target":{"node":0,"path":"translation"}}]))
    doc.update(bufferViews=views,accessors=accessors,buffers=[dict(byteLength=len(data),
            uri="data:application/octet-stream;base64,"+base64.b64encode(data).decode())])
    return json.dumps(doc).encode()

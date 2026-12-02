-- @name        WeaponFX
-- @author      z3n1337
-- @version     3.0
-- @description Custom viewmodel and attachments chams with your own HLSL shader support.

-- WeaponFX (MIT, Garagoro/WeaponFX) draws custom HLSL shaders on the local
-- viewmodel only. Place WeaponFX.dll and the shaders/ folder in:
--   C:\nix\scripts\WeaponFX\
-- Custom .hlsl shaders dropped into C:\nix\scripts\WeaponFX\shaders\ are
-- picked up automatically on script load.
--
-- On start the script checks GitHub for a newer WeaponFX.dll (SHA-256 of the
-- local file vs. the latest release) and shows a notice if they differ.

local ffi = require('ffi')

package.preload['native_scan'] = function(...)
-- BEGIN EMBED lib/native_scan.lua
-- Byte-signature lookup in the Nixware image for native_subtabs / native_header.
-- Each function is tried at its known RVA first; only on a mismatch (another build) is .text scanned,
-- and then the signature must match exactly once. Patterns: "48 8b ?? ..", ?? = any byte.
local ffi=require("ffi")
for _,decl in ipairs{
    "typedef struct {void* base;void* allocation;uint32_t allocation_protect;uint32_t pad;"..
    " size_t size;uint32_t state;uint32_t protect;uint32_t kind;uint32_t pad2;} NWSCAN_MEMORY_INFO;",
    "size_t VirtualQuery(const void*,void*,size_t);",
} do pcall(ffi.cdef,decl) end
local M={}
local function check(ok,what) assert(ok,"Native scan: "..what) end
local function query(address)
    local info=ffi.new("NWSCAN_MEMORY_INFO[1]")
    if ffi.C.VirtualQuery(ffi.cast("void*",address),info,ffi.sizeof(info[0]))==0 then return nil end
    return info[0]
end
local function readable(address,size)
    local n=tonumber(ffi.cast("uintptr_t",address))
    if n<65536 or n>0x7fffffffffff then return false end
    local info=query(address)
    return info~=nil and info.state==0x1000 and bit.band(info.protect,0x101)==0
        and n+size<=tonumber(ffi.cast("uintptr_t",info.base))+tonumber(info.size)
end
local parsed={}
local function parse(s)
    if parsed[s] then return parsed[s] end
    local p={}
    for t in s:gmatch("%S+") do p[#p+1]=t=="??" and -1 or tonumber(t,16) end
    check(#p>=4 and p[1]>=0 and p[2]>=0 and p[3]>=0 and p[4]>=0,"pattern must start with 4 fixed bytes")
    parsed[s]=p
    return p
end
local function match(base,p)
    for i=1,#p do if p[i]>=0 and base[i-1]~=p[i] then return false end end
    return true
end
-- Pattern check at an address, safe on any pointer.
function M.fingerprint(address,pattern)
    local p=parse(pattern)
    return readable(address,#p) and match(ffi.cast("uint8_t*",address),p)
end
-- Image layout from any pointer into it (e.g. a vtable): header page, .text (RX), .rdata.
-- Returns .text start (uint8_t*), .text size, .rdata start.
function M.image(pointer)
    local region=query(pointer);check(region,"image region")
    local head=query(region.allocation);check(head,"image header")
    local T=ffi.cast("uint8_t*",region.allocation)+head.size
    local text=query(T);check(text and text.protect==0x20 and text.state==0x1000,".text")
    local size=tonumber(text.size)
    return T,size,T+size
end
local found={} -- [T address][name] = address, so repeated calls in one script scan once
-- list = {name={rva, pattern}}; returns {name=uint8_t* address}, errors if any is missing or ambiguous.
function M.find(T,size,list)
    local key=tostring(ffi.cast("uintptr_t",T))
    local cache=found[key] or {};found[key]=cache
    local out,missing,longest={},{},0
    for name,f in pairs(list) do
        local p=parse(f[2])
        if cache[name] then out[name]=cache[name]
        elseif f[1]+#p<=size and match(T+f[1],p) then out[name]=T+f[1]
        else missing[#missing+1]={name=name,p=p,count=0};longest=math.max(longest,#p) end
    end
    if #missing>0 then
        -- shortcut: only 16-byte aligned starts (MSVC/clang function alignment); scan bytewise if a build drops it
        local first={}
        for _,m in ipairs(missing) do
            local p=m.p
            local k=p[1]+p[2]*256+p[3]*65536+p[4]*16777216
            first[k]=first[k] or {}
            table.insert(first[k],m)
        end
        local words=ffi.cast("uint32_t*",T)
        for i=0,math.floor((size-longest)/16) do
            local l=first[words[i*4]]
            if l then
                for _,m in ipairs(l) do
                    if match(T+i*16,m.p) then m.count=m.count+1;m.at=T+i*16 end
                end
            end
        end
        for _,m in ipairs(missing) do
            check(m.count==1,"signature "..m.name.." matched "..m.count.." times")
            out[m.name]=m.at
        end
    end
    for name,address in pairs(out) do cache[name]=address end
    return out
end
return M
-- END EMBED lib/native_scan.lua
end
package.preload['native_subtabs'] = function(...)
-- BEGIN EMBED lib/native_subtabs.lua
-- Native sidebar sub-tabs (chevron rows like Visuals > Player) under a script tab.
-- Install to %SystemDrive%\nix\scripts\lib\ with native_scan.lua (+ native_header.lua for :header) and load with require('native_subtabs').
-- Usage: local t = require('native_subtabs')(id, title, {'Page 1', 'Page 2'})
--        t.pages[i]:section(...)  -- build controls, then t:mount() once.
-- Every layout assumption is checked before writing; shutdown puts everything back.
local ffi=require("ffi")
-- each declaration separately: the host script or another lib may have declared VirtualQuery already
pcall(ffi.cdef,"typedef struct {void* base;void* allocation;uint32_t allocation_protect;uint32_t pad;"..
    " size_t size;uint32_t state;uint32_t protect;uint32_t kind;uint32_t pad2;} NWTABS_MEMORY_INFO;")
pcall(ffi.cdef,"size_t VirtualQuery(const void*,void*,size_t);")
local function check(ok,what) assert(ok,"Native subtabs: unsupported layout ("..what..")") end
local function readable(address,size)
    local n=tonumber(ffi.cast("uintptr_t",address))
    if n<65536 or n>0x7fffffffffff or size<0 or size>262144 then return false end
    local info=ffi.new("NWTABS_MEMORY_INFO[1]")
    if ffi.C.VirtualQuery(ffi.cast("void*",address),info,ffi.sizeof(info[0]))==0 then return false end
    return info[0].state==0x1000 and bit.band(info[0].protect,0x101)==0
        and n+size<=tonumber(ffi.cast("uintptr_t",info[0].base))+tonumber(info[0].size)
end
local function node(address)
    check(readable(address,0x710),"node memory")
    local q=ffi.cast("uint64_t*",address)
    check(q[13]==ffi.cast("uint64_t",q),"self handle")
    return q
end
local function unwrap(path)
    local object=assert(ui.find_object(path),"Native subtabs: template not found")
    local p=ffi.cast("uint64_t*",object)
    check(p[0]==ffi.cast("uint64_t",p+1),"Lua wrapper")
    return node(p[1])
end
local function children(q)
    check(q[17]<=q[18] and q[18]<=q[19],"child vector")
    local size=tonumber(q[18]-q[17])
    check(size%8==0 and size<=4096,"child count")
    check(size==0 or readable(q[17],size),"child memory")
    return ffi.cast("uint64_t*",q[17]),size/8
end
local function createNativeSubtabs(id,title,labels)
    assert(type(id)=="string" and #id>=1 and #id<=20 and id:match("^[%w_]+$"),
        "Native subtabs: use an id of 1-20 letters, digits or underscores")
    assert(type(title)=="string" and #title>0,"Native subtabs: title required")
    assert(type(labels)=="table" and #labels>=1 and #labels<=16,
        "Native subtabs: expected 1-16 page names")
    for i=1,#labels do
        assert(type(labels[i])=="string" and #labels[i]>0,"Native subtabs: empty page name")
    end
    local brand=unwrap({locales.brand})
    local template=unwrap({locales.brand,locales.ragebot,locales.menu.ragebot.aimbot.id})
    local parent=node(template[14])
    check(parent[0]==template[0] and parent[1]~=template[1],"tab/subtab types")
    local nav=ffi.cast("uint64_t*",brand[0x748/8])
    check(readable(nav,0x260) and nav[2]==brand[13],"navigator")
    check(nav[0x190/8]>=nav[0x188/8] and tonumber(nav[0x190/8]-nav[0x188/8])%64==0,"navigation groups")
    local scan=require("native_scan")
    local T,size=scan.image(parent[0])
    -- navigator rebuild, RVA from "prod Dec 1 2026"; other builds are found by signature
    local address=scan.find(T,size,{rebuild={0xEA940,"41 57 41 56 41 55 41 54 56 57 55 53 48 83 ec 58 48 89 ce 48 ff 81 c8 01 00 00 48 81 c1 88 01 00 00"}}).rebuild
    local rebuild=ffi.cast("void(__fastcall*)(void*)",address)
    -- its vector insert call (at +0x232 on that build)
    local call
    for o=0,0x400 do
        if scan.fingerprint(address+o,"49 8d 4c 24 e8 4c 8d 44 24 38 e8") then call=address+o+10;break end
    end
    check(call,"vector insert call")
    local insertAddress=call+5+ffi.cast("int32_t*",call+1)[0]
    check(scan.fingerprint(insertAddress,"41 57 41 56 41 55 41 54 56 57 53 48 83 ec 20 48 89 ce 48 b8 ff ff ff ff ff ff ff 1f"),"vector insert signature")
    local insert=ffi.cast("void*(__fastcall*)(void*,void*,const uint64_t*)",insertAddress)
    local function newTab(id,label)
        local before={}
        local list,count=children(brand)
        for i=0,count-1 do before[tostring(list[i])]=true end
        local api=assert(ui.tab(id,label))
        local added
        list,count=children(brand)
        for i=0,count-1 do
            if not before[tostring(list[i])] then check(not added,"single added tab");added=node(list[i]) end
        end
        check(added and added[0]==parent[0] and added[1]==parent[1],"created tab")
        return api,added
    end
    local root,rootq=newTab(id.."_root",title)
    local slots={}
    for i=1,#labels do slots[i]=root:section(id.."_slot_"..i,"","left") end
    local pages,rows={},{}
    for i,label in ipairs(labels) do
        local api,q=newTab(id.."_page_"..i,label)
        pages[i]=api
        rows[i]={q=q,type=q[1],parent=q[14],index=q[15],generation=q[16],style=ffi.cast("uint8_t*",q)[0x6f3]}
    end
    local self={root=root,pages=pages,rows=rows,mounted=false,slots=slots}
    function self:mount()
        if self.mounted then return end
        local list,count=children(rootq)
        check(count==#rows,"reserved child slots")
        local reserved={}
        for i=0,count-1 do reserved[i+1]=list[i] end
        local removed={}
        for _,entry in ipairs(rows) do removed[tostring(entry.q[13])]=true end
        local source,total=children(brand)
        local found=0
        for i=0,total-1 do if removed[tostring(source[i])] then found=found+1 end end
        check(found==#rows,"top-level membership")
        events.shutdown(function()
            if not self.mounted then return end
            local dest,n=children(rootq)
            check(n==#rows,"restore slots")
            for i,entry in ipairs(rows) do
                dest[i-1]=reserved[i]
                local q=entry.q
                q[1]=entry.type;q[14]=entry.parent;q[15]=entry.index;q[16]=entry.generation
                ffi.cast("uint8_t*",q)[0x6f3]=entry.style
                if brand[18]<brand[19] then
                    ffi.cast("uint64_t*",brand[18])[0]=q[13];brand[18]=brand[18]+8
                else
                    local value=ffi.new("uint64_t[1]",q[13])
                    insert(brand+17,ffi.cast("void*",brand[18]),value)
                end
            end
            rebuild(nav)
            self.mounted=false
        end)
        self.mounted=true
        local target=0
        for i=0,total-1 do if not removed[tostring(source[i])] then source[target]=source[i];target=target+1 end end
        brand[18]=brand[17]+target*8
        for i,entry in ipairs(rows) do
            local q=entry.q
            list[i-1]=q[13];q[1]=template[1]
            q[14]=rootq[13];q[15]=rootq[5];q[16]=rootq[6]
            ffi.cast("uint8_t*",q)[0x6f3]=1
        end
        rebuild(nav)
        check(ffi.cast("uint8_t*",rootq)[0x6f4]==1,"rebuilt subtab group")
    end
    -- Top-bar switch on page i, after mount(); see lib/native_header.lua.
    function self:header(i,...)
        check(self.mounted and rows[i],"header after mount on an existing page")
        return require("native_header")(rows[i].q,...)
    end
    return self
end

return createNativeSubtabs
-- END EMBED lib/native_subtabs.lua
end
package.preload['native_header'] = function(...)
-- BEGIN EMBED lib/native_header.lua
-- Native top-bar switch (like Visuals > Player "Enemy / Local Player") on a script tab or sub-tab.
-- Install to %SystemDrive%\nix\scripts\lib\ with native_scan.lua and load with require('native_header').
-- Usage: local mode = require('native_header')({locales.brand, 'My tab'}, 'Enemy', 'Local Player')
--        2 or 3 option names; mode.get() -> 1..n, mode.set(i)
--        hide controls with ctrl:visible_if(function() return mode.get()==2 end)
-- The target is a ui.find_object path table or a raw tab/sub-tab node pointer (e.g. from native_subtabs).
-- Every native function is found by signature (lib/native_scan.lua) before it is called.
-- shutdown detaches the switch, destroys its native objects and frees its memory.
local ffi=require("ffi")
-- each declaration separately: another script lib may have declared the WinAPI ones already
for _,decl in ipairs{
    "typedef struct {void* base;void* allocation;uint32_t allocation_protect;uint32_t pad;"..
    " size_t size;uint32_t state;uint32_t protect;uint32_t kind;uint32_t pad2;} NWHDR_MEMORY_INFO;",
    "size_t VirtualQuery(const void*,void*,size_t);",
    "void* GetProcessHeap(void);",
    "void* HeapAlloc(void*,uint32_t,size_t);",
    "int HeapFree(void*,uint32_t,void*);",
} do pcall(ffi.cdef,decl) end
local function check(ok,what) assert(ok,"Native header: unsupported layout ("..what..")") end
local function query(address)
    local info=ffi.new("NWHDR_MEMORY_INFO[1]")
    if ffi.C.VirtualQuery(ffi.cast("void*",address),info,ffi.sizeof(info[0]))==0 then return nil end
    return info[0]
end
local function readable(address,size)
    local n=tonumber(ffi.cast("uintptr_t",address))
    if n<65536 or n>0x7fffffffffff then return false end
    local info=query(address)
    return info~=nil and info.state==0x1000 and bit.band(info.protect,0x101)==0
        and n+size<=tonumber(ffi.cast("uintptr_t",info.base))+tonumber(info.size)
end
local function resolve(target)
    local q
    if type(target)=="table" then
        local object=assert(ui.find_object(target),"Native header: tab not found")
        local p=ffi.cast("uint64_t*",object)
        check(p[0]==ffi.cast("uint64_t",p+1),"Lua wrapper")
        q=ffi.cast("uint64_t*",p[1])
    else
        q=ffi.cast("uint64_t*",target)
    end
    check(readable(q,0x710) and q[13]==ffi.cast("uint64_t",q),"node")
    check(readable(q[1],0x20) and readable(ffi.cast("uint64_t*",q[1])[1],8),"node type")
    local kind=ffi.string(ffi.cast("const char*",ffi.cast("uint64_t*",q[1])[1]))
    check(kind=="Tab" or kind=="SubTab","target is "..kind..", expected a tab")
    return q
end
local scan=require("native_scan")
-- RVAs from the start of nixware .text ("prod Dec 1 2026"); other builds are found by signature.
-- gv0/sv0: std::function impl thunks; their vtables are the lea targets inside, get/set follow at +0x20.
local fns={
    strip={0x8AC290,"41 57 41 56 41 55 41 54 56 57 55 53 48 83 ec 28 4c 89 c3 49 89 d6 48 89 ce 4c 8b 6a 28 4c 8b 62 30 b9 98 0c 00 00 e8"},
    item={0x8AC630,"41 57 41 56 41 55 41 54 56 57 55 53 48 83 ec 38 0f 29 74 24 20 0f 28 f3 4c 89 c3 49 89 d6 48 89 ce 4c 8b 6a 28 4c 8b 62 30 b9 a8 05 00 00 e8"},
    label={0xB4D00,"56 57 53 48 83 ec 40 48 89 ce c7 01 00 00 00 00 48 8d 79 08 48 85 d2 74 26 80 3a 00 74 21 48 89 54 24 30 48 89 d1 e8"},
    empty={0x4D9EC0,"56 57 53 48 83 ec 30 48 89 c8 c7 01 00 00 00 00 48 8d 79 08 8b 0d ?? ?? ?? ?? 8b 15 ?? ?? ?? ?? 65 4c 8b 04 25 58 00 00 00 49 8b 14 d0 3b 8a 40 00 00 00"},
    build={0x593A20,"41 57 41 56 41 55 41 54 56 57 55 53 48 81 ec 88 01 00 00 4d 89 cc 4c 89 c3 49 89 d7 48 89 cf 48 8d 94 24 48 01 00 00 4c 89 c1 e8 ?? ?? ?? ?? 48 8d 05 ?? ?? ?? ?? 48 89 44 24 38"},
    push={0xD3D50,"48 89 c8 0f 10 42 28 0f 11 01 48 8b 0d ?? ?? ?? ?? 48 89 48 10 c6 40 18 01 48 89 05 ?? ?? ?? ?? c3"},
    pop={0xD3D80,"80 79 18 01 75 20 48 39 0d ?? ?? ?? ?? 75 17 48 8b 41 10 48 89 05 ?? ?? ?? ?? 48 c7 41 10 00 00 00 00 c6 41 18 00 c3"},
    count={0x131E90,"56 57 48 83 ec 28 48 89 c8 48 8b 89 40 02 00 00 48 3b 88 20 02 00 00 0f 85 ?? ?? ?? ?? 48 8b 88 28 02 00 00 4c 8b 80 30 02 00 00"},
    dirty={0x75FC0,"56 57 53 48 83 ec 20 48 89 ce 48 8b 1d ?? ?? ?? ?? 48 ff c3 48 89 1d ?? ?? ?? ?? 48 89 99 18 01 00 00"},
    sethdr={0xDC9E0,"56 57 53 48 83 ec 20 48 89 ce 48 85 d2 74 65 48 83 7a 70 00 48 8b 3d ?? ?? ?? ?? 74 5e 48 85 ff 75 22 b9 98 00 00 00 48 89 d3"},
    gv0={0xCADFE0,"48 89 d0 48 8d 15 ?? ?? ?? ?? 48 89 10 48 8b 49 08 48 89 48 08 c3 cc cc cc cc cc cc cc cc cc cc 48 8b 41 08 8b 80 90 02 00 00 c3"},
    sv0={0xCADEE0,"48 89 d0 48 8d 15 ?? ?? ?? ?? 48 89 10 48 8b 49 08 48 89 48 08 c3 cc cc cc cc cc cc cc cc cc cc 56 57 48 83 ec 28 48 8b 79 08 8b 02 89 44 24 20 48 8b 8f 80 02 00 00"},
}
local function createNativeHeader(target,...)
    local names={...}
    assert(#names>=2 and #names<=3,"Native header: expected 2 or 3 option names")
    for _,name in ipairs(names) do assert(type(name)=="string" and #name>0,"Native header: empty option name") end
    local page=resolve(target)
    -- the node vtable lives in the nixware image
    local T,size=scan.image(page[0])
    local A=scan.find(T,size,fns)
    local function lea(thunk) return ffi.cast("uint64_t*",thunk+10+ffi.cast("int32_t*",thunk+6)[0]) end
    local gv,sv=lea(A.gv0),lea(A.sv0)
    check(readable(gv,24) and readable(sv,24),"vtables")
    local function at(p) return ffi.cast("uint64_t",p) end
    check(gv[0]==at(A.gv0) and gv[2]==at(A.gv0+0x20) and sv[0]==at(A.sv0) and sv[2]==at(A.sv0+0x20),"vtable slots")
    local heap=ffi.C.GetProcessHeap()
    local ctx=ffi.cast("uint8_t*",ffi.C.HeapAlloc(heap,8,0x300))
    assert(ctx~=nil,"Native header: out of memory")
    ffi.cast("uint64_t*",ctx+0x2b0)[0]=-1ULL -- makes the native setter skip its config-table write
    local label=ffi.cast("void*(__fastcall*)(void*,const char*)",A.label)
    local function L(s) local b=ffi.new("uint8_t[64]");label(b,s);return b end
    local out=ffi.new("uint64_t[16]")
    ffi.cast("void*(__fastcall*)(void*,void*,void*)",A.strip)(out,page,L(""))
    local strip=out[0];check(strip~=0,"strip")
    out[0]=0
    ffi.cast("void*(__fastcall*)(void*,void*,void*,float)",A.item)(out,ffi.cast("void*",strip),L(""),200)
    local item=out[0];check(item~=0,"item")
    local destroy=ffi.cast("uint64_t*",ffi.cast("uint64_t*",strip)[0])[0]
    check(scan.fingerprint(destroy,"56 57 48 83 ec 28 89 d7 48 89 ce e8 ?? ?? ?? ?? 40 f6 c7 01"),"strip destructor")
    -- std::function config: getter and setter impls reading/writing ctx+0x290
    local cfg=ffi.new("uint64_t[26]")
    cfg[0]=ffi.cast("uint64_t",gv);cfg[1]=ffi.cast("uint64_t",ctx);cfg[7]=ffi.cast("uint64_t",cfg)
    cfg[8]=ffi.cast("uint64_t",sv);cfg[9]=ffi.cast("uint64_t",ctx);cfg[15]=ffi.cast("uint64_t",cfg+8)
    local opts=ffi.new("uint8_t[0x78]")
    for i=1,3 do
        if names[i] then label(opts+(i-1)*0x28,names[i]) else ffi.cast("void*(__fastcall*)(void*)",A.empty)(opts+(i-1)*0x28) end
    end
    local scope=ffi.new("uint8_t[0x40]")
    out[0]=0
    ffi.cast("void*(__fastcall*)(void*,void*)",A.push)(scope,ffi.cast("void*",item))
    ffi.cast("void*(__fastcall*)(void*,void*,void*,void*)",A.build)(out,L(""),cfg,opts)
    ffi.cast("void(__fastcall*)(void*)",A.pop)(scope)
    local group=ffi.cast("uint8_t*",out[0]);check(group~=nil,"toggle")
    ffi.cast("void*(__fastcall*)(void*,int)",A.count)(group,#names)
    if group[0x582]==0 then ffi.cast("void(__fastcall*)(void*)",A.dirty)(group) end
    group[0x582]=1 -- hide the toggle's own caption
    local sethdr=ffi.cast("void(__fastcall*)(void*,void*)",A.sethdr)
    sethdr(page,ffi.cast("void*",strip))
    events.shutdown(function()
        sethdr(page,nil)
        -- deleting destructor: detaches from the page and destroys HeaderItem and ToggleGroup too
        ffi.cast("void*(__fastcall*)(void*,int)",destroy)(ffi.cast("void*",strip),1)
        ffi.C.HeapFree(heap,0,ctx)
    end)
    local value=ffi.cast("int32_t*",ctx+0x290)
    return {
        get=function() return value[0]+1 end,
        set=function(i) assert(type(i)=="number" and i>=1 and i<=#names and i%1==0,"Native header: bad option");value[0]=i-1 end,
    }
end

return createNativeHeader
-- END EMBED lib/native_header.lua
end

ffi.cdef[[
typedef void* HMODULE;
typedef struct { uint32_t lo, hi; } WFX_FILETIME;
typedef struct {
    uint32_t     dwFileAttributes;
    WFX_FILETIME ftCreationTime, ftLastAccessTime, ftLastWriteTime;
    uint32_t     nFileSizeHigh, nFileSizeLow, dwReserved0, dwReserved1;
    char         cFileName[260];
    char         cAlternateFileName[14];
} WFX_FIND_DATAA;

HMODULE  GetModuleHandleA(const char* name);
const char* GetCommandLineA(void);
HMODULE  LoadLibraryA(const char* path);
void*    GetProcAddress(HMODULE module, const char* name);
uint32_t GetLastError(void);
void*    FindFirstFileA(const char* pattern, WFX_FIND_DATAA* data);
int      FindNextFileA(void* find, WFX_FIND_DATAA* data);
int      FindClose(void* find);
uint32_t GetFileAttributesA(const char* path);
void*    FindFirstChangeNotificationA(const char* path, int watch_subtree, uint32_t notify_filter);
int      FindNextChangeNotification(void* handle);
int      FindCloseChangeNotification(void* handle);
uint32_t WaitForSingleObject(void* handle, uint32_t timeout_ms);
]]

ffi.cdef[[
typedef void* HINTERNET;
HINTERNET InternetOpenA(const char* agent, uint32_t access, const char* proxy, const char* bypass, uint32_t flags);
HINTERNET InternetOpenUrlA(HINTERNET session, const char* url, const char* headers, uint32_t headers_len, uint32_t flags, uintptr_t context);
int       InternetReadFile(HINTERNET file, void* buffer, uint32_t size, uint32_t* read);
int       InternetSetOptionA(HINTERNET handle, uint32_t option, void* buffer, uint32_t size);
int       InternetCloseHandle(HINTERNET handle);
int32_t   BCryptHash(void* alg, const uint8_t* secret, uint32_t secret_len, const uint8_t* input, uint32_t input_len, uint8_t* output, uint32_t output_len);
void*     ShellExecuteA(void* hwnd, const char* verb, const char* file, const char* params, const char* dir, int show);
]]

local C = ffi.C
local DLL_NAME = 'WeaponFX.dll'
local OTHER_DLL_NAME = 'WeaponFX_beta.dll'   -- the other loader's: never both at once

local function file_exists(path)
    return path ~= nil and path ~= '' and C.GetFileAttributesA(path) ~= 0xFFFFFFFF
end

-- Nixware keeps scripts in %SystemDrive%\nix\scripts (documented default: C:)
local DATA_DIR = (os.getenv('SystemDrive') or 'C:') .. '\\nix\\scripts\\WeaponFX'
local SHADER_DIR = DATA_DIR .. '\\shaders'
local INI_PATH = DATA_DIR .. '\\weaponfx.ini'
local DLL_PATH = DATA_DIR .. '\\' .. DLL_NAME
local COMPONENTS = { x = 1, y = 2, z = 3, w = 4 }

local function log(text) print('[weaponfx] ' .. text) end

-- Shaders -------------------------------------------------------------------

local function list_shader_files()
    local out = {}
    local data = ffi.new('WFX_FIND_DATAA')
    local h = C.FindFirstFileA(SHADER_DIR .. '\\*.hlsl', data)
    if ffi.cast('intptr_t', h) == -1 then return out end
    repeat
        local name = ffi.string(data.cFileName)
        if not name:find('^_') and name ~= 'debug.hlsl' and name ~= 'sky.hlsl' then
            out[#out + 1] = name
        end
    until C.FindNextFileA(h, data) == 0
    C.FindClose(h)
    table.sort(out)
    return out
end

local function read_file(path)
    local f = io.open(path, 'rb')
    if not f then return nil end
    local s = f:read('*a')
    f:close()
    return s
end

local function parse_header(source)
    local info = { tex0 = false, params = {} }
    local last, last_indent
    for line in source:gmatch('[^\r\n]*') do
        local body = line:match('^//(.*)$')
        if not body then
            if line:find('%S') then break end
        else
            local indent, rest = body:match('^(%s*)(.*)$')
            local slot, comps, text = rest:match('^param(%d)%.([xyzw]+)%s+(.*)$')
            if slot then
                last = { slot = tonumber(slot), comps = comps, text = text }
                last_indent = #indent
                info.params[#info.params + 1] = last
            elseif rest:find('^tex0%s') then
                info.tex0 = true
                last = nil
            elseif rest:find('^@colours') then
                info.colours_always = true   -- colour pickers without the "Custom" checkbox
                last = nil
            elseif rest:find('^@overlay') then
                info.overlay = true   -- drawn over the skin instead of replacing it
                last = nil
            elseif last and #indent > last_indent + 1 and rest ~= '' then
                last.text = last.text .. ' ' .. rest
            else
                last = nil
            end
        end
    end
    return info
end

local function defaults_of(text)
    local out = {}
    local list = text:match('default%s+([%-%d%.%s]+)')
    if list then
        for n in list:gmatch('%-?%d*%.?%d+') do out[#out + 1] = tonumber(n) end
    end
    return out
end

local function title_case(s)
    return s:gsub('(%a)([%w_]*)', function(a, b) return a:upper() .. b end)
end

local function short_label(text)
    local s = text:gsub('%s*%(.*$', ''):gsub('%s*:.*$', '')
    s = title_case(s)
    if #s > 36 then s = s:sub(1, 33) .. '...' end
    return s
end

local function is_colour(p)
    return #p.comps == 3 and (p.text:lower():find('colou?r') or p.text:lower():find('tint')) ~= nil
end

local function make_shader_entry(file)
    local src = read_file(SHADER_DIR .. '\\' .. file)
    return {
        file = file,
        key  = file:gsub('%.hlsl$', ''):gsub('[^%w_]', '_'),
        info = src and parse_header(src) or { tex0 = false, params = {} },
        -- A shader that samples the scene behind it (the viewmodel's scene copy): it cannot
        -- run on the attachments, which are drawn in the world view.
        scene = src ~= nil and (src:find('SceneAt', 1, true) or src:find('g_fxScene', 1, true) or src:find('g_fxDepth', 1, true)) ~= nil,
    }
end

local function format_shader_name(file)
    return title_case(file:gsub('%.hlsl$', ''):gsub('_', ' '))
end

-- "None": built into the DLL (shader = builtin:none), the model as the game draws it. Always the
-- first entry: hot-loaded shaders are appended after the files, so nothing goes before it.
local NONE_FILE = 'builtin:none'
local shader_files = list_shader_files()
local shaders = { { file = NONE_FILE, key = 'builtin_none', none = true, info = { tex0 = false, params = {} } } }
local known_shader_files = {}
for _, file in ipairs(shader_files) do
    known_shader_files[file:lower()] = true
    shaders[#shaders + 1] = make_shader_entry(file)
end
if #shader_files == 0 then
    log('no shaders in ' .. SHADER_DIR .. '; copy the shaders folder there and reload')
end

local shader_names = {}
for i, s in ipairs(shaders) do
    shader_names[i] = s.none and 'None' or format_shader_name(s.file)
end

-- Update check -------------------------------------------------------------
-- Compares SHA-256 of the local WeaponFX.dll with the hash CI writes into the
-- latest release notes. Any failure is silent. Nothing is downloaded.

local RELEASES_API = 'https://api.github.com/repos/z3nghoul/WeaponFX-nixware-lua/releases/latest'
local RELEASES_PAGE = 'https://github.com/z3nghoul/WeaponFX-nixware-lua/releases/latest'
local FORUM_URL = 'https://nixware.cc/workshop/1376/rate' -- review page; the button is hidden while empty
local dll_state = 'checking' -- checking | missing | unknown | outdated | current
local ready = false -- set once the update check is done; settings stay hidden until then

local function fetch_release_body()
    local wininet = ffi.load('wininet')
    local session = wininet.InternetOpenA('WeaponFX-loader', 0, nil, nil, 0)
    if session == nil then return nil end

    local timeout = ffi.new('uint32_t[1]', 3000)
    for _, option in ipairs({ 2, 5, 6 }) do -- connect, send, receive
        wininet.InternetSetOptionA(session, option, timeout, 4)
    end

    local headers = 'Accept: application/vnd.github+json\r\n'
    -- RELOAD | NO_CACHE_WRITE | NO_UI
    local file = wininet.InternetOpenUrlA(session, RELEASES_API, headers, #headers, 0x84000200, 0)
    if file == nil then
        wininet.InternetCloseHandle(session)
        return nil
    end

    local parts, total = {}, 0
    local buf = ffi.new('uint8_t[8192]')
    local got = ffi.new('uint32_t[1]')
    while total < 262144 do
        if wininet.InternetReadFile(file, buf, 8192, got) == 0 or got[0] == 0 then break end
        parts[#parts + 1] = ffi.string(buf, got[0])
        total = total + got[0]
    end
    wininet.InternetCloseHandle(file)
    wininet.InternetCloseHandle(session)
    return table.concat(parts)
end

local function sha256_hex(data)
    local bcrypt = ffi.load('bcrypt')
    local out = ffi.new('uint8_t[32]')
    -- 0x41 = BCRYPT_SHA256_ALG_HANDLE (pseudo handle, Windows 10+)
    if bcrypt.BCryptHash(ffi.cast('void*', 0x41), nil, 0, data, #data, out, 32) ~= 0 then return nil end
    local hex = {}
    for i = 0, 31 do hex[#hex + 1] = ('%02X'):format(out[i]) end
    return table.concat(hex)
end

local function check_for_update()
    dll_state = 'unknown'
    local dll = read_file(DLL_PATH)
    if not dll then
        dll_state = 'missing'
        return
    end
    local local_hash = sha256_hex(dll)
    local body = fetch_release_body()
    if not local_hash or not body then return end
    local remote_hash = body:match('WeaponFX%.dll[^%w]*SHA%-256[^%w]*(%x+)')
    if not remote_hash or #remote_hash ~= 64 then return end
    dll_state = remote_hash:upper() == local_hash and 'current' or 'outdated'
end

local function open_url(url)
    ffi.load('shell32').ShellExecuteA(nil, 'open', url, nil, nil, 1)
end

-- UI: native sidebar sub-tabs (Home / Weapon / Gloves / Hands / Sleeves / Attachments),
-- falling back to one tab with a tab selector if the menu layout differs ----

local dirty = true
local function mark_dirty() dirty = true end

local TARGET_SPECS = {
    { prefix = 'weapon',  label = 'Weapon',  section = 'default', default_on = true  },
    { prefix = 'gloves',  label = 'Gloves',  section = 'gloves',  default_on = false },
    { prefix = 'hands',   label = 'Hands',   section = 'hands',   default_on = false },
    { prefix = 'sleeves', label = 'Sleeves', section = 'sleeves', default_on = false },
    -- Your own character's attachments in the world view (third person): the grenades on the
    -- belt, the pistol on the hip, the weapon on the back and in the hand. Never anyone else's.
    { prefix = 'attachments', label = 'Attachments', section = 'attachments', default_on = false, copy_from = 1, builtin_chams = true,
      -- See-through built-in chams on world attachments do not match the cheat's: opaque only.
      builtin_opaque = true },
}

local tab_names = { 'Home' }
for i, spec in ipairs(TARGET_SPECS) do tab_names[i + 1] = spec.label end

-- Per-user layout choice, kept outside the Nixware config so loading a config does not change it.
local LAYOUT_PATH = DATA_DIR .. '\\layout.txt'
local want_classic = (read_file(LAYOUT_PATH) or ''):find('classic', 1, true) ~= nil

local ui_nav = { switches = {}, target_secs = {} }
local left, right
do
    local TAB_ID = 'weaponfx'
    local TAB_TITLE = 'WeaponFX'
    local ok, subtabs = false, 'classic layout chosen on Home'
    if not want_classic then
        ok, subtabs = pcall(function()
            return require('native_subtabs')(TAB_ID, TAB_TITLE, tab_names)
        end)
    end
    ui_nav.native = ok
    if ok then
        ui_nav.subtabs = subtabs
        left = subtabs.pages[1]:section('main_sec', 'General', 'left')
        right = subtabs.pages[1]:section('side_sec', 'Settings', 'right')
        for i, spec in ipairs(TARGET_SPECS) do
            ui_nav.target_secs[i] = subtabs.pages[i + 1]:section(spec.prefix .. '_left', 'Settings', 'left')
        end
        ui_nav.charm_sec = subtabs.pages[2]:section('weapon_right', 'Charm', 'right')
    else
        log('native menu unavailable, using the classic layout: ' .. tostring(subtabs))
        ui_nav.tab = assert(ui.tab(TAB_ID, TAB_TITLE))
        left = ui_nav.tab:section('main_sec', 'General', 'left')
        right = ui_nav.tab:section('side_sec', 'Settings', 'right')
        local sel = left:list('tab_selector', 'Tab selector', tab_names, 0)
        sel:order(-1)
        sel:set(0) -- always start on Home, whatever the config or a reload restored
        ui_nav.selector = sel
    end
end

function ui_nav.page_visible(index)
    return ui_nav.native or ui_nav.selector:get() == index
end

function ui_nav.non_home_visible()
    return ui_nav.native or ui_nav.selector:get() ~= 0
end

function ui_nav.target_parent(index)
    return ui_nav.native and ui_nav.target_secs[index] or right
end

function ui_nav.charm_parent()
    return ui_nav.native and ui_nav.charm_sec or right
end

-- Home: feedback + update status
-- CS2 lets a DLL in only when started with -insecure. Without it LoadLibrary "succeeds" and
-- nothing is loaded, so the script checks the game's command line before trying.
local no_insecure = not ffi.string(C.GetCommandLineA()):lower():find('-insecure', 1, true)

local show_outdated_notice
do
    local function on_home() return ui_nav.page_visible(0) end

    local feedback = left:header('feedback_card', 'Feedback')
    if ui_nav.native then feedback:order(-2) end
    feedback:visible_if(on_home)
    feedback:label('Thanks for using WeaponFX!')
    feedback:label('Please leave a review, it helps a lot.')
    feedback:button('forum_open', 'Leave a review', function() open_url(FORUM_URL) end)
        :visible_if(function() return FORUM_URL ~= '' end)

    -- The menu is built once at load, so the switch applies on the next script load.
    feedback:button('layout_switch', ui_nav.native and 'Use classic layout' or 'Use modern layout', function()
        local f = io.open(LAYOUT_PATH, 'w')
        if not f then log('cannot write ' .. LAYOUT_PATH) return end
        f:write(ui_nav.native and 'classic' or 'modern')
        f:close()
        local msg = 'Layout saved, reload the script to apply it'
        log(msg)
        if notify and notify.show then pcall(notify.show, 'WeaponFX', msg) end
    end)

    -- Card captions are fixed, so the outdated state gets a card of its own.
    local function is_loading() return not ready end
    local function is_missing() return ready and dll_state == 'missing' end
    local function is_unknown() return ready and dll_state == 'unknown' end
    local function is_outdated() return ready and dll_state == 'outdated' end
    local function is_current() return ready and dll_state == 'current' end

    local checking = right:header('update_card', 'DLL update')
    checking:visible_if(function() return on_home() and (is_loading() or is_unknown()) end)
    checking:label('Checking for updates...'):visible_if(is_loading)
    checking:label('Update check unavailable.'):visible_if(is_unknown)

    local missing = right:header('update_missing_card', 'DLL NOT FOUND!')
    missing:visible_if(function() return on_home() and is_missing() end)
    missing:label('WeaponFX.dll is missing.')
    missing:label('Download the full package from releases.')
    missing:label('Extract it into the scripts folder.')
    missing:button('missing_open', 'Open releases page', function() open_url(RELEASES_PAGE) end)

    local good = right:header('update_ok_card', 'You are good to go')
    good:visible_if(function() return on_home() and is_current() end)
    good:label('DLL is up to date.')

    local alert = right:header('update_alert_card', 'UPDATE THE DLL!')
    alert:visible_if(function() return on_home() and is_outdated() end)
    alert:label('New release: better stability and bugfixes.')
    alert:button('update_open', 'Open releases page', function() open_url(RELEASES_PAGE) end)

    local insecure = right:header('insecure_card', 'START CS2 WITH -INSECURE!')
    insecure:visible_if(function() return on_home() and no_insecure end)
    insecure:label('WeaponFX cannot load without it.')
    insecure:label('Steam -> CS2 -> Properties ->')
    insecure:label('Launch options: add -insecure,')
    insecure:label('then restart the game.')

    -- Always on Home, whatever the DLL state, so the notice can be switched back on before it is needed.
    local notices = right:header('notices_card', 'Notices')
    notices:visible_if(on_home)
    show_outdated_notice = notices:checkbox('home_outdated_notice', 'Outdated DLL notice', true)

    -- Switching the notice off asks first: the box goes back on until "Yes, hide" is pressed.
    -- (set() does not call on_change, so neither the undo nor the yes comes back here.)
    local asking = false
    local function is_asking() return asking end
    show_outdated_notice:on_change(function()
        if show_outdated_notice:get() then asking = false return end
        show_outdated_notice:set(true)
        asking = true
        if notify and notify.show then pcall(notify.show, 'WeaponFX', 'Hide the outdated DLL notice? Confirm it in WeaponFX -> Home') end
    end)
    notices:label('Hide it? Without the notice you will not'):visible_if(is_asking)
    notices:label('know when WeaponFX.dll is out of date.'):visible_if(is_asking)
    notices:button('notice_off_yes', 'Yes, hide', function()
        asking = false
        show_outdated_notice:set(false)
    end):visible_if(is_asking)
    notices:button('notice_off_no', 'Cancel', function() asking = false end):visible_if(is_asking)
end

local function shader_controls(container, prefix, shader, is_visible)
    local controls = {}
    for _, p in ipairs(shader.info.params) do
        local base = ('%s_%s_p%d%s'):format(prefix, shader.key, p.slot, p.comps)
        local defaults = defaults_of(p.text)
        local label = short_label(p.text)
        if is_colour(p) and shader.info.colours_always then
            -- Always shown, starting at the header's default (a new id: the old one held the white
            -- that went with the checkbox).
            local r, g, b = defaults[1] or 1, defaults[2] or defaults[1] or 1, defaults[3] or defaults[1] or 1
            local def = color(math.floor(r * 255 + 0.5), math.floor(g * 255 + 0.5), math.floor(b * 255 + 0.5), 255)
            local col = container:color_edit(base .. '_c', label, def)
            col:order(4)
            col:visible_if(is_visible)
            col:on_change(mark_dirty)
            controls[#controls + 1] = { kind = 'colour', slot = p.slot, col = col, default_col = def }
        elseif is_colour(p) then
            local on = container:checkbox(base .. '_on', 'Custom ' .. label, false)
            local col = container:color_edit(base .. '_col', label, color(255, 255, 255))
            on:order(4)
            col:order(4)
            on:visible_if(is_visible)
            col:visible_if(function() return is_visible() and on:get() end)
            on:on_change(mark_dirty)
            col:on_change(mark_dirty)
            controls[#controls + 1] = { kind = 'colour', slot = p.slot, on = on, col = col }
        else
            local text = p.text:lower()
            for i = 1, #p.comps do
                local comp = p.comps:sub(i, i)
                local d = defaults[i] or defaults[1] or 0
                local max = text:find('0%.%.1') and 1 or (d > 0 and d * 4 or 1)
                local min = (text:find('negative') or text:find('<%s*0')) and -max or 0
                -- A range written in the header ("0..50") sets the slider's ends.
                local lo, hi = text:match('(%-?%d*%.?%d+)%.%.(%-?%d*%.?%d+)')
                if lo and hi and tonumber(hi) > tonumber(lo) then min, max = tonumber(lo), tonumber(hi) end
                local name = #p.comps > 1 and (label .. ' (' .. comp:upper() .. ')') or label
                local s = container:slider_float(base .. comp, name, d, min, max)
                s:order(4)
                s:format(max <= 2 and '%.2f' or '%.1f')
                s:tooltip(('param%d.%s - %s'):format(p.slot, comp, p.text))
                s:visible_if(is_visible)
                s:on_change(mark_dirty)
                controls[#controls + 1] = { kind = 'value', slot = p.slot, comp = COMPONENTS[comp], ctl = s, default = d }
            end
        end
    end
    return controls
end

-- Assigned below, once the Mode control exists.
local is_adv = function() return false end

-- The Shader combo. Built again when its items or its label change; a rebuilt widget has no
-- on_change of its own, so it is attached here every time.
local function make_shader_combo(t)
    if t.ctl.shader then t.ctl.shader:remove() end
    local sh = t.sec:combo(t.prefix .. '_shader', 'Shader', t.names, 0)
    sh:order(2)
    sh:visible_if(t.show_params)
    sh:on_change(function()
        local cur = t.list[t.ctl.shader:get() + 1]
        if cur then t.ctl.shader_name:set(cur.file) end
        mark_dirty()
    end)
    t.ctl.shader = sh
end

-- Weapon in Advanced: the card keeps Enable, Mode and Overrides; the shader (Master and the
-- overrides) is set in the Advanced card.
TARGET_SPECS[1].params_gate = function() return not is_adv() end

local targets = {}
local function make_target(spec, card_visible, parent)
    local prefix = spec.prefix
    -- spec.sec: drawn inside another target's card (the Advanced settings in the Weapon card).
    local sec = spec.sec
    if not sec then
        sec = (parent or right):header(prefix .. '_card', spec.label)
        sec:visible_if(card_visible)
    end

    local en = sec:checkbox(prefix .. '_en', spec.enable_label or ('Enable ' .. spec.label), spec.default_on)
    en:order(0)
    en:on_change(mark_dirty)
    -- spec.gate: a switch above the card's own (the charm's Enable Charm over Override charm).
    local function gate() return not spec.gate or spec.gate() end
    -- spec.forced: the switch is taken as on and not shown (the charm while the weapon is off).
    local function forced() return spec.forced ~= nil and spec.forced() end
    en:visible_if(function() return not spec.hide_enable and gate() and not forced() end)

    local function en_on() return (en:get() or forced()) and gate() end

    local same, builtin, builtin_mat, builtin_col
    local function using_builtin() return en_on() and builtin ~= nil and builtin:get() end
    local function using_same() return en_on() and same ~= nil and same:get() and not using_builtin() end
    local function show_own()
        return en_on() and not using_same() and not using_builtin()
    end
    local function show_params() return show_own() and (not spec.params_gate or spec.params_gate()) end

    if spec.copy_from then
        same = sec:checkbox(prefix .. '_same_weapon', 'Same as Weapon', false)
        same:order(1)
        -- build_section copies the Weapon card's controls, which hold Global in Advanced too.
        same:tooltip('Uses the Global weapon settings')
        same:visible_if(function() return en_on() and not using_builtin() end)
        same:on_change(mark_dirty)
    end
    if spec.builtin_chams then
        local BUILTIN_MATERIALS = { 'Default', 'Solid', 'Flat', 'Bloom', 'Latex', 'Glow', 'Metallic', 'Wireframe' }
        builtin = sec:checkbox(prefix .. '_use_builtin', 'Use built-in chams', false)
        builtin:order(1)
        builtin:visible_if(function() return en_on() and not (same and same:get()) end)
        builtin:on_change(mark_dirty)

        builtin_mat = sec:combo(prefix .. '_builtin_mat', 'Material', BUILTIN_MATERIALS, 1)
        builtin_mat:order(2)
        builtin_mat:visible_if(using_builtin)
        builtin_mat:on_change(mark_dirty)

        builtin_col = sec:color_edit(prefix .. '_builtin_col', 'Color', color(255, 255, 255, 255))
        builtin_col:order(3)
        builtin_col:visible_if(using_builtin)
        if spec.builtin_opaque then
            -- The picker has an alpha slider the API cannot hide: it snaps back to 255.
            builtin_col:tooltip('Opacity is not supported here: the colour stays opaque')
            builtin_col:on_change(function()
                local c = builtin_col:get()
                local a = c and (c.a or c[4]) or 255
                if a < 255 then builtin_col:set(color(c.r or c[1], c.g or c[2], c.b or c[3], 255)) end
                mark_dirty()
            end)
        else
            builtin_col:on_change(mark_dirty)
        end
    end

    local list, names = {}, {}
    for i, s in ipairs(shaders) do
        list[i] = s
        names[i] = shader_names[i]
    end

    local t = {
        prefix = prefix,
        section = spec.section,
        sec = sec,
        list = list,
        names = names,
        copy_from = spec.copy_from,
        show_own = show_own,
        show_params = show_params,
        ctl = {
            enable = en,
            same = same,
            builtin = builtin,
            builtin_mat = builtin_mat,
            builtin_col = builtin_col,
        },
        builtin_opaque = spec.builtin_opaque,
    }

    local sh_name = sec:input_string(prefix .. '_shader_name', '', '')
    sh_name:visible(false)

    t.ctl.shader_name = sh_name
    make_shader_combo(t)
    local sh = t.ctl.shader

    -- Restore selection by filename so adding/removing .hlsl files never shifts the chosen shader.
    local saved_file = sh_name:get()
    if saved_file ~= '' then
        for i, s in ipairs(list) do
            if s.file:lower() == saved_file:lower() then
                if sh:get() ~= i - 1 then sh:set(i - 1) end
                break
            end
        end
    else
        local cur = list[sh:get() + 1]
        if cur then sh_name:set(cur.file) end
    end

    local sep1 = sec:separator()
    sep1:order(3)
    sep1:visible_if(show_params)

    local per_shader = {}
    for i, s in ipairs(list) do
        local idx = i
        local function is_shader_visible()
            return show_params() and t.ctl.shader:get() == idx - 1
        end
        per_shader[i] = shader_controls(sec, prefix, s, is_shader_visible)
    end
    t.ctl.per_shader = per_shader

    local tex0 = sec:input_string(prefix .. '_tex0', 'Mask Texture (e.g. masks\\awp_stock.png)', '')
    tex0:order(5)
    tex0:text_size(0)
    tex0:visible_if(function()
        if not show_params() then return false end
        local s = t.list[t.ctl.shader:get() + 1]
        return s ~= nil and s.info.tex0
    end)
    tex0:on_change(mark_dirty)
    t.ctl.tex0 = tex0
    return t
end

-- Above the Weapon card: the mode and the weapon being edited. Never hidden by Enable Weapon - they
-- drive the charm's settings too. Built before the cards so it is drawn first; filled further down.
local mode_card = ui_nav.target_parent(1):header('weapon_mode_card', 'Weapon mode')
mode_card:visible_if(function() return ready and ui_nav.page_visible(1) end)

for index, spec in ipairs(TARGET_SPECS) do
    targets[#targets + 1] = make_target(spec, function() return ready and ui_nav.page_visible(index) end, ui_nav.target_parent(index))
end

-- Advanced: the settings of the weapon picked in Weapon mode (Global or an override), inside the
-- Weapon card under Enable Weapon (the Weapon card's own shader controls hide in Advanced).
-- Not a section of its own: write_ini skips it.
do
    local t = make_target({ prefix = 'weapon_ovr', label = 'Weapon settings', section = 'default', default_on = true, hide_enable = true,
                            sec = targets[1].sec,
                            params_gate = function() return is_adv() and targets[1].ctl.enable:get() end })
    t.virtual = true
    t.ctl.enable:set(true)
    targets[#targets + 1] = t
end

-- Hot-pickup for newly added .hlsl files (event-driven via OS folder watch,
-- zero background directory scanning and no script reload required).
local shader_watch_handle
do
    -- 0x1 = FILE_NOTIFY_CHANGE_FILE_NAME (fires only on add / delete / rename)
    local h = C.FindFirstChangeNotificationA(SHADER_DIR, 0, 1)
    if h ~= nil and ffi.cast('intptr_t', h) ~= -1 then
        shader_watch_handle = h
    end
end

local next_watch_poll = 0

local function add_shaders_hot(new_files)
    if #new_files == 0 then return end
    local dirty_targets = {}
    local added_names = {}
    for _, file in ipairs(new_files) do
        local entry = make_shader_entry(file)
        local display = format_shader_name(file)
        known_shader_files[file:lower()] = true
        shaders[#shaders + 1] = entry
        shader_names[#shader_names + 1] = display
        added_names[#added_names + 1] = display

        for ti, t in ipairs(targets) do
            local idx = #t.list + 1
            t.list[idx] = entry
            t.names[idx] = display
            local function is_shader_visible()
                return t.show_params() and t.ctl.shader:get() == idx - 1
            end
            t.ctl.per_shader[idx] = shader_controls(t.sec, t.prefix, entry, is_shader_visible)
            dirty_targets[ti] = true
        end
        log('hot-loaded new shader: ' .. file)
    end
    for ti in pairs(dirty_targets) do
        make_shader_combo(targets[ti])
    end
    if notify and notify.show then
        local msg = #added_names == 1 and ('New shader: ' .. added_names[1]) or ('Added ' .. #added_names .. ' new shaders')
        pcall(notify.show, 'WeaponFX', msg)
    end
end

local function poll_new_shaders()
    if not shader_watch_handle then return end
    if ui.is_open and not ui.is_open() then return end
    local now = os.clock()
    if now < next_watch_poll then return end
    next_watch_poll = now + 0.5
    -- Non-blocking check (0 ms): zero disk I/O until the OS signals a directory change.
    if C.WaitForSingleObject(shader_watch_handle, 0) ~= 0 then return end
    -- Drain coalesced notifications before scanning once.
    while C.FindNextChangeNotification(shader_watch_handle) ~= 0 do
        if C.WaitForSingleObject(shader_watch_handle, 0) ~= 0 then break end
    end
    local current, added = list_shader_files(), {}
    for _, file in ipairs(current) do
        if not known_shader_files[file:lower()] then
            added[#added + 1] = file
        end
    end
    add_shaders_hot(added)
end

-- Config file ---------------------------------------------------------------

local function num(v) return (('%.4f'):format(v):gsub('%.?0+$', '')) end

local function channel(c, name, index)
    local v = c[name] or c[index] or 255
    return v / 255
end


local function build_section(t)
    if t.ctl.builtin and t.ctl.builtin:get() then
        local preset = t.ctl.builtin_mat:get()
        local col = t.ctl.builtin_col:get()
        local r, g, b, a = channel(col, 'r', 1), channel(col, 'g', 2), channel(col, 'b', 3), channel(col, 'a', 4)
        if t.builtin_opaque then a = 1 end
        local mode = not t.ctl.enable:get() and 'off' or (preset == 0 and 'overlay' or 'replace')
        return table.concat({
            ('[%s]'):format(t.section),
            'mode   = ' .. mode,
            'shader = builtin:nixware',
            ('param0 = %s %s %s %d'):format(num(r), num(g), num(b), preset),
            ('param1 = %s 0 0 0'):format(num(a)),
            'param2 = 0 0 0 0',
            'param3 = 0 0 0 0',
        }, '\n')
    end
    local src = (t.ctl.same and t.ctl.same:get() and t.copy_from and targets[t.copy_from]) or t
    local c = src.ctl
    local index = c.shader:get() + 1
    local list = src.list or shaders
    local shader = list[index] or list[1]
    local lines = {
        ('[%s]'):format(t.section),
        'mode   = ' .. (not t.ctl.enable:get() and 'off' or (shader.info.overlay and 'overlay' or 'replace')),
        'shader = ' .. (shader.none and NONE_FILE or ('shaders\\' .. shader.file)),
    }
    if t.section == 'default' then lines[#lines + 1] = 'vmdepth = 1' end
    local params = { [0] = { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0, 0, 0, 0 } }
    for _, p in ipairs(c.per_shader[index] or {}) do
        local v = params[p.slot]
        if v and p.kind == 'value' then
            v[p.comp] = p.ctl:get()
        elseif v and p.kind == 'colour' and (not p.on or p.on:get()) then
            local col = p.col:get()
            v[1], v[2], v[3] = channel(col, 'r', 1), channel(col, 'g', 2), channel(col, 'b', 3)
        end
    end
    for slot = 0, 3 do
        local v = params[slot]
        lines[#lines + 1] = ('param%d = %s %s %s %s'):format(slot, num(v[1]), num(v[2]), num(v[3]), num(v[4]))
    end
    local tex = c.tex0:get():gsub('[\r\n]', '')
    if shader.info.tex0 and tex ~= '' then lines[#lines + 1] = 'tex0   = ' .. tex end
    return table.concat(lines, '\n')
end

-- Weapon: Simple / Advanced -------------------------------------------------
-- Simple: one setting for every weapon ([default] in weaponfx.ini).
-- Advanced: a weapon can have settings of its own. The DLL already reads a section named after the
-- weapon's model file ([weapon_snip_awp]) over [default], key by key, so a weapon with its own
-- settings is just one more section. The Weapon controls show one profile at a time (the Simple
-- settings, or the picked weapon's); the others are kept as the text of their ini section.

local WEAPON_ADV = {
    { 'Glock-18', 'weapon_pist_glock18' }, { 'P2000', 'weapon_pist_hkp2000' }, { 'USP-S', 'weapon_pist_usp_silencer' },
    { 'Dual Berettas', 'weapon_pist_elite' }, { 'P250', 'weapon_pist_p250' }, { 'Tec-9', 'weapon_pist_tec9' },
    { 'Five-SeveN', 'weapon_pist_fiveseven' }, { 'CZ75-Auto', 'weapon_pist_cz75a' }, { 'Desert Eagle', 'weapon_pist_deagle' },
    { 'R8 Revolver', 'weapon_pist_revolver' }, { 'Zeus x27', 'weapon_pist_taser' },
    { 'MAC-10', 'weapon_smg_mac10' }, { 'MP9', 'weapon_smg_mp9' }, { 'MP7', 'weapon_smg_mp7' }, { 'MP5-SD', 'weapon_smg_mp5sd' },
    { 'UMP-45', 'weapon_smg_ump45' }, { 'P90', 'weapon_smg_p90' }, { 'PP-Bizon', 'weapon_smg_bizon' },
    { 'Galil AR', 'weapon_rif_galilar' }, { 'FAMAS', 'weapon_rif_famas' }, { 'AK-47', 'weapon_rif_ak47' },
    { 'M4A4', 'weapon_rif_m4a4' }, { 'M4A1-S', 'weapon_rif_m4a1_silencer' }, { 'SG 553', 'weapon_rif_sg556' },
    { 'AUG', 'weapon_rif_aug' },
    { 'SSG 08', 'weapon_snip_ssg08' }, { 'AWP', 'weapon_snip_awp' }, { 'SCAR-20', 'weapon_snip_scar20' },
    { 'G3SG1', 'weapon_snip_g3sg1' },
    { 'Nova', 'weapon_shot_nova' }, { 'XM1014', 'weapon_shot_xm1014' }, { 'Sawed-Off', 'weapon_shot_sawedoff' },
    { 'MAG-7', 'weapon_shot_mag7' }, { 'M249', 'weapon_mach_m249' }, { 'Negev', 'weapon_mach_negev' },
    { 'HE Grenade', 'weapon_hegrenade' }, { 'Flashbang', 'weapon_flashbang' }, { 'Smoke Grenade', 'weapon_smokegrenade' },
    { 'Molotov', 'weapon_molotov' }, { 'Incendiary Grenade', 'weapon_incendiarygrenade' }, { 'Decoy Grenade', 'weapon_decoy' },
    { 'C4', 'weapon_c4' }, { 'Knife', 'weapon_knife' }, { 'Butterfly Knife', 'weapon_knife_butterfly' },
    { 'Karambit', 'weapon_knife_karambit' }, { 'M9 Bayonet', 'weapon_knife_m9_bayonet' }, { 'Bayonet', 'weapon_knife_bayonet' },
    { 'Flip Knife', 'weapon_knife_flip' }, { 'Gut Knife', 'weapon_knife_gut' }, { 'Huntsman Knife', 'weapon_knife_tactical' },
    { 'Falchion Knife', 'weapon_knife_falchion' }, { 'Shadow Daggers', 'weapon_knife_push' },
    { 'Bowie Knife', 'weapon_knife_survival_bowie' }, { 'Navaja Knife', 'weapon_knife_gypsy_jackknife' },
    { 'Stiletto Knife', 'weapon_knife_stiletto' }, { 'Talon Knife', 'weapon_knife_widowmaker' },
    { 'Ursus Knife', 'weapon_knife_ursus' }, { 'Skeleton Knife', 'weapon_knife_skeleton' },
}

local weapon_t = targets[1]
local ovr_t = targets[#targets]   -- the Advanced card
local profiles = {}   -- 'default' and the active overrides: section name -> the ini section as text, header included
local parked = {}     -- overrides unticked in the Overrides list, kept so ticking them again brings them back
local ovr_shown       -- the profile the Advanced card shows: 'default' (Master), an override, or nil (Simple)
local settle_frames = 0   -- frames since the start: control values restored after it are not edits
local last_mask   -- the Overrides list the profiles follow
local edit_stem = 'default'
local edit_items = { 'default' }   -- the section behind each row of the Advanced card's Weapon combo
local mode_ctl, ov_ctl, edit_ctl
local bit = require('bit')
local ini_charm = {}   -- the charm's sections as the file had them: profile stem ('default' or a weapon) -> text

is_adv = function() return mode_ctl ~= nil and mode_ctl:get() == 1 end

local function has_bit(m, i) return bit.band(m, bit.lshift(1ULL, i)) ~= 0ULL end

local LABEL = {}
for _, w in ipairs(WEAPON_ADV) do LABEL[w[2]] = w[1] end
local function label_of(stem) return LABEL[stem] or stem end

local function rename_section(text, name)
    return (text:gsub('^%[[^%]]*%]', '[' .. name .. ']', 1))
end

-- A card's controls as an ini section named `name`.
local function live_text(t, name)
    local text = rename_section(build_section(t), name)
    if name ~= 'default' then text = text:gsub('\nvmdepth = 1', '') end
    return text
end

local function parse_section(text)
    local out = {}
    for line in text:gmatch('[^\n]+') do
        local k, v = line:match('^%s*([%w_]+)%s*=%s*(.-)%s*$')
        if k then out[k:lower()] = v end
    end
    return out
end

-- Puts a section's values into a card's controls (set() does not call on_change).
local function load_controls(t, text, keep_enable)
    local sec = parse_section(text)
    if not keep_enable then t.ctl.enable:set((sec.mode or 'off') ~= 'off') end
    -- Built-in chams (cards that have them): param0 = r g b material, param1.x = alpha.
    if t.ctl.builtin then
        local builtin = (sec.shader or ''):lower() == 'builtin:nixware'
        t.ctl.builtin:set(builtin)
        if builtin then
            local r, g, b, m = (sec.param0 or ''):match('(%S+)%s+(%S+)%s+(%S+)%s+(%S+)')
            local a = (sec.param1 or ''):match('(%S+)')
            local function c255(v) return math.floor((tonumber(v) or 1) * 255 + 0.5) end
            t.ctl.builtin_mat:set(math.floor(tonumber(m) or 1))
            t.ctl.builtin_col:set(color(c255(r), c255(g), c255(b), c255(a)))
            return
        end
    end
    local file = (sec.shader or ''):match('([^\\/]+)$')
    local idx
    if file then
        for i, e in ipairs(t.list) do
            if e.file:lower() == file:lower() then idx = i break end
        end
    end
    if idx then
        t.ctl.shader:set(idx - 1)
        if t.ctl.shader_name then t.ctl.shader_name:set(t.list[idx].file) end
    else
        idx = t.ctl.shader:get() + 1
    end
    local P, written = {}, {}
    for slot = 0, 3 do
        local a, b, c, d = (sec['param' .. slot] or ''):match('(%S+)%s+(%S+)%s+(%S+)%s+(%S+)')
        P[slot] = { tonumber(a) or 0, tonumber(b) or 0, tonumber(c) or 0, tonumber(d) or 0 }
        written[slot] = a ~= nil
    end
    for _, p in ipairs(t.ctl.per_shader[idx] or {}) do
        if p.kind == 'value' then
            -- 0 is a real value (the shaders take 0 as 0); only a parameter the section does not have at
            -- all gets the shader's default.
            if written[p.slot] then
                p.ctl:set(P[p.slot][p.comp] or 0)
            else
                p.ctl:set(p.default or 0)
            end
        else
            local v = P[p.slot] or { 0, 0, 0, 0 }
            if v[1] + v[2] + v[3] > 0 then
                if p.on then p.on:set(true) end
                p.col:set(color(math.floor(v[1] * 255 + 0.5), math.floor(v[2] * 255 + 0.5), math.floor(v[3] * 255 + 0.5), 255))
            elseif p.on then
                p.on:set(false)
            else
                p.col:set(p.default_col)
            end
        end
    end
    t.ctl.tex0:set(sec.tex0 or '')
end

-- The shader settings alone (no header, mode or vmdepth): what the two cards compare.
local function shader_part(text)
    local out = {}
    for line in text:gmatch('[^\n]+') do
        local k = line:match('^%s*([%w_]+)%s*=')
        if k and k ~= 'mode' and k ~= 'vmdepth' then out[#out + 1] = line end
    end
    return table.concat(out, '\n')
end

-- Writes the cards back into the profiles. In Advanced, Master is edited in the Advanced card and
-- copied into the Weapon card's (hidden) controls, which Simple and "Same as Weapon" use.
local function flush_weapon()
    local master = live_text(weapon_t, 'default')
    if ovr_shown == 'default' then
        local mirror = live_text(ovr_t, 'default')
        if shader_part(mirror) ~= shader_part(master) then
            if settle_frames > 30 then
                load_controls(weapon_t, mirror, true)
                master = live_text(weapon_t, 'default')
            else
                load_controls(ovr_t, master, true)   -- restored after the start: stale, not an edit
            end
        end
    elseif ovr_shown and profiles[ovr_shown] then
        profiles[ovr_shown] = live_text(ovr_t, ovr_shown)
    end
    profiles.default = master
end

-- A new override starts as a copy of the Master settings.
local function copy_of_default(stem)
    return (rename_section(profiles.default or live_text(weapon_t, 'default'), stem):gsub('\nvmdepth = 1', ''))
end

-- A change of the mode or of the weapon picked in the Advanced card.
local function refresh_weapon()
    flush_weapon()
    local want = is_adv() and (profiles[edit_stem] and edit_stem or 'default') or nil
    if want ~= ovr_shown then
        if want then load_controls(ovr_t, profiles[want], true) end
        ovr_shown = want
    end
    mark_dirty()
end

local function on_edit()
    edit_stem = edit_items[(edit_ctl and edit_ctl:get() or 0) + 1] or 'default'
    refresh_weapon()
end

-- The Advanced card's Weapon combo: Master and every active override. Its rows change with the
-- Overrides list, so the widget is built again under the same id (that replaces the items).
local function rebuild_edit()
    local names = {}
    for s in pairs(profiles) do
        if s ~= 'default' then names[#names + 1] = s end
    end
    table.sort(names, function(a, b) return label_of(a) < label_of(b) end)
    edit_items = { 'default' }
    local labels = { 'Global' }
    for _, s in ipairs(names) do
        edit_items[#edit_items + 1] = s
        labels[#labels + 1] = label_of(s)
    end
    if not profiles[edit_stem] then edit_stem = 'default' end
    local idx = 0
    for i, s in ipairs(edit_items) do
        if s == edit_stem then idx = i - 1 end
    end
    if edit_ctl then edit_ctl:remove() end
    edit_ctl = mode_card:combo('weapon_adv_edit', 'Weapon', labels, 0)
    edit_ctl:order(4)
    edit_ctl:visible_if(function() return is_adv() end)
    edit_ctl:tooltip('Global: the settings of every weapon without an override')
    edit_ctl:set(idx)
    edit_ctl:on_change(on_edit)
end

-- The Overrides list changed: ticked weapons get their own section, unticked ones are parked.
local function sync_overrides()
    local m = ov_ctl:get()
    last_mask = m
    local want = {}
    for i, w in ipairs(WEAPON_ADV) do
        if has_bit(m, i - 1) then want[w[2]] = true end
    end
    flush_weapon()
    for s in pairs(want) do
        if not profiles[s] then
            profiles[s] = parked[s] or copy_of_default(s)
            parked[s] = nil
        end
    end
    for s, text in pairs(profiles) do
        if s ~= 'default' and not want[s] then
            -- An untouched copy is dropped: nothing of it to keep.
            if text ~= copy_of_default(s) then parked[s] = text end
            profiles[s] = nil
        end
    end
    rebuild_edit()
    refresh_weapon()
end

-- Nixware restores control values after the script's first run without calling on_change, so
-- the cards are checked against the controls every frame instead of trusting the handlers alone.
local function weapon_tick()
    if settle_frames <= 30 then settle_frames = settle_frames + 1 end
    if ov_ctl:get() ~= last_mask then
        sync_overrides()
        return
    end
    local stem = edit_items[(edit_ctl and edit_ctl:get() or 0) + 1] or 'default'
    if stem ~= edit_stem then edit_stem = stem end
    local want = is_adv() and (profiles[edit_stem] and edit_stem or 'default') or nil
    if want ~= ovr_shown then refresh_weapon() end
end

do
    local sec = mode_card
    mode_ctl = sec:combo('weapon_mode', 'Mode', { 'Simple', 'Advanced' }, 0)
    mode_ctl:order(1)
    mode_ctl:tooltip('Simple: one shader for every weapon. Advanced: a Global shader plus weapons with their own, set in the Weapon settings card')
    local names = {}
    for i, w in ipairs(WEAPON_ADV) do names[i] = w[1] end
    ov_ctl = sec:multicombo('weapon_adv_overrides', 'Overrides', names, 0)
    ov_ctl:order(3)
    ov_ctl:visible_if(function() return is_adv() end)
    ov_ctl:tooltip('Weapons with settings of their own; every other weapon uses the Global shader')
    mode_ctl:on_change(refresh_weapon)
    ov_ctl:on_change(sync_overrides)
end

-- The sections written before: the Master settings, the overrides (also the ones parked by Simple)
-- and the unticked ones.
do
    local text = read_file(INI_PATH)
    if text then
        local all, cur, buf = {}, nil, {}
        local function commit() if cur then all[cur] = table.concat(buf, '\n') end end
        for line in text:gmatch('[^\r\n]+') do
            local name = line:match('^%s*%[([^%]]+)%]%s*$')
            if name then
                commit()
                cur = name
                buf = { line }
            elseif cur then
                buf[#buf + 1] = line
            end
        end
        commit()
        local RESERVED = { default = true, gloves = true, hands = true, sleeves = true, attachments = true }
        -- Sections written under a wrong model name by older versions (the DLL never applied them):
        -- taken over under the model's real name.
        local RENAMED = { weapon_rif_m4a1 = 'weapon_rif_m4a4', weapon_pist_cz_75 = 'weapon_pist_cz75a' }
        local moves = {}
        for name, body in pairs(all) do
            local prefix, stem = name:match('^(adv_%a+:)(.+)$')
            local real = RENAMED[(stem or name):lower()]
            if real then moves[#moves + 1] = { name, (prefix or '') .. real, body } end
        end
        for _, m in ipairs(moves) do
            all[m[1]] = nil
            if not all[m[2]] then all[m[2]] = rename_section(m[3], m[2]) end
        end
        for name, body in pairs(all) do
            local n = name:lower()
            -- The charm's: [charm] / [charm_<weapon>] live, [charmoff] / [charmoff:<weapon>] kept while unused.
            local cstem = (n == 'charm' or n == 'charmoff') and 'default'
                or name:match('^[Cc][Hh][Aa][Rr][Mm]_(.+)$') or name:match('^[Cc][Hh][Aa][Rr][Mm][Oo][Ff][Ff]:(.+)$')
            if cstem then
                if n:find('^charmoff') or not ini_charm[cstem] then ini_charm[cstem] = body end   -- the kept copy wins
            elseif n == 'default' then
                profiles.default = body
            elseif n:find('^adv_off:') then
                local real = name:sub(9)
                if real ~= '' then profiles[real] = rename_section(body, real) end
            elseif n:find('^adv_rm:') then
                local real = name:sub(8)
                if real ~= '' then parked[real] = rename_section(body, real) end
            elseif not RESERVED[n] and not n:find('^glove_') then
                profiles[name] = body
            end
        end
    end
    -- The Overrides list follows the file; a section of a weapon not in the list is parked (kept).
    local m = 0ULL
    local idx = {}
    for i, w in ipairs(WEAPON_ADV) do idx[w[2]] = i - 1 end
    for s in pairs(profiles) do
        if s ~= 'default' then
            if idx[s] then
                m = bit.bor(m, bit.lshift(1ULL, idx[s]))
            else
                parked[s] = profiles[s]
                profiles[s] = nil
            end
        end
    end
    ov_ctl:set(m)
    last_mask = m
    if profiles.default then load_controls(weapon_t, profiles.default) end
    rebuild_edit()
    refresh_weapon()
end

-- Charm -----------------------------------------------------------------------
-- The charm (keychain) hung on the weapon, with a switch of its own (Enable Charm), apart from the
-- weapon's. "Override charm" off: the charm copies the weapon's settings - shader, parameters, the
-- Simple / Advanced override of the weapon in hands - even while the weapon's effect is off.
-- On: its own settings, following the Weapon card's mode - one for every charm in Simple ([charm]);
-- in Advanced the Master ([charm]) and each override weapon ([charm_<weapon>]), the one picked in
-- the Advanced card's Weapon combo being the one the Charm card shows. Either way the file gets
-- [charm] / [charm_<weapon>] with the mode set by Enable Charm; the charm's own profiles are kept
-- as [charmoff] / [charmoff:<weapon>], which the DLL never reads.
local charm_t, charm_on
local charm_profiles = {}   -- 'default' and weapon stems -> the section text, header included
local charm_shown = 'default'   -- the profile the Charm card's controls hold
do
    charm_t = make_target({ prefix = 'charm', label = 'Charm', section = 'charm', default_on = false,
                            enable_label = 'Override charm', builtin_chams = true, hide_enable = true,
                            gate = function() return charm_on ~= nil and charm_on:get() end,
                            -- Weapon off: nothing to copy, the charm has its own settings and no Same as Weapon.
                            forced = function() return not targets[1].ctl.enable:get() end },
        function() return ready and ui_nav.page_visible(1) end, ui_nav.charm_parent())
    charm_t.charm = true
    charm_on = charm_t.sec:checkbox('charm_on', 'Enable Charm', false)
    charm_on:order(-1)
    charm_on:on_change(mark_dirty)
    charm_on:tooltip('The charm on the weapon in hands, whatever the weapon\'s own Enable says')
    charm_t.ctl.on = charm_on
    -- Same as Weapon: the charm copies the weapon it hangs on - in Advanced that weapon's own override
    -- (Global when it has none), in Simple the one setting. Off: the charm's own settings (one for every
    -- charm in Simple; in Advanced Global and each override weapon, the one picked in Weapon mode).
    -- It is the inverse of the hidden Override switch (charm_en), which the rest of the code reads.
    local same = charm_t.sec:checkbox('charm_same_weapon', 'Same as Weapon', true)
    same:order(0)
    same:visible_if(function() return charm_on:get() and targets[1].ctl.enable:get() end)
    same:tooltip('Uses the settings of the weapon the charm hangs on (its own override in Advanced)')
    same:on_change(function()
        charm_t.ctl.enable:set(not same:get())
        mark_dirty()
    end)
    charm_t.ctl.same = same   -- saved with the team profiles; copy_from is unset, so build_section ignores it
    targets[#targets + 1] = charm_t
    for stem, text in pairs(ini_charm) do charm_profiles[stem] = text end
    if charm_profiles.default then load_controls(charm_t, charm_profiles.default, true) end
end

local function charm_section(stem) return stem == 'default' and 'charm' or ('charm_' .. stem) end
local function charm_want() return (is_adv() and profiles[edit_stem]) and edit_stem or 'default' end

local function flush_charm()
    if charm_shown then charm_profiles[charm_shown] = live_text(charm_t, charm_section(charm_shown)) end
end

-- Once a frame: the Charm card follows the profile picked for the weapon.
local function charm_tick()
    local want = charm_want()
    if want == charm_shown then return end
    flush_charm()
    if not charm_profiles[want] then
        charm_profiles[want] = rename_section(charm_profiles.default or live_text(charm_t, 'charm'), charm_section(want))
    end
    load_controls(charm_t, charm_profiles[want], true)
    charm_shown = want
    mark_dirty()
end

-- A section's mode as `on` says, whatever it was written with (a copy of a weapon that is off says
-- "off"): overlay or replace from its shader, the way build_section picks it.
local function with_mode(text, on)
    local sec = parse_section(text)
    local mode = 'off'
    if on then
        local shader = (sec.shader or ''):lower()
        if shader == 'builtin:nixware' then
            local preset = tonumber((sec.param0 or ''):match('%S+%s+%S+%s+%S+%s+(%S+)')) or 1
            mode = preset == 0 and 'overlay' or 'replace'
        else
            local file = shader:match('([^\\/]+)$') or ''
            mode = 'replace'
            for _, e in ipairs(shaders) do
                if e.file:lower() == file then mode = e.info.overlay and 'overlay' or 'replace' break end
            end
        end
    end
    text = text:gsub('\nvmdepth%s*=%s*%d+', '')
    local n
    text, n = text:gsub('\nmode%s*=%s*%w+', '\nmode   = ' .. mode, 1)
    if n == 0 then text = text:gsub('^(%[[^%]]*%])', '%1\nmode   = ' .. mode, 1) end
    return text
end

local function sorted_keys(t)
    local out = {}
    for k in pairs(t) do out[#out + 1] = k end
    table.sort(out)
    return out
end

-- The charm's sections for the file.
local function charm_parts(parts)
    flush_charm()
    local on = charm_on:get()
    local own = charm_t.ctl.enable:get() or not weapon_t.ctl.enable:get()   -- weapon off: always its own
    -- Live: the Master, and in Advanced each override weapon - the charm's own, or the weapon's copied.
    local src = own and charm_profiles or profiles
    for _, stem in ipairs(sorted_keys(src)) do
        if stem == 'default' or (is_adv() and profiles[stem] ~= nil) then
            parts[#parts + 1] = with_mode(rename_section(src[stem], charm_section(stem)), on)
        end
    end
    -- The charm's own profiles, kept for when Override is ticked again.
    for _, stem in ipairs(sorted_keys(charm_profiles)) do
        parts[#parts + 1] = rename_section(charm_profiles[stem], stem == 'default' and 'charmoff' or ('charmoff:' .. stem))
    end
end

-- Every shader file the ini names, for the DLL to compile ahead of a weapon swap.
local wanted_prewarm = {}

local last_written
-- Whether the file's [attachments] is on: the profile of the team you play for, not the one on
-- screen. nil until the first write. Read by attach_enabled (the indices, the third-person flag).
local attach_live

-- Team profiles (T / CT) -----------------------------------------------------
-- Skins differ per team (each side's loadout has its own weapons, gloves and agent), so every tab
-- has a T and a CT profile. The Profile switch picks which one the tabs show and edit; in a match
-- the file the DLL reads is always the profile of the team you play for. A profile is the value
-- of every control plus the Advanced overrides, kept as text in hidden strings of the config, and
-- the ini text it makes, so the team not on screen can still be written.
local TEAM_NAMES = { 'T', 'CT' }
function ui_nav.make_team_sel()
    local s = left:list('profile_selector', 'Profile', TEAM_NAMES, 0)
    s:order(0)
    s:visible_if(function() return ready and ui_nav.non_home_visible() end)   -- not on Home in classic
    s:tooltip('Which team the tabs show and edit. In a match the profile of your team is used')
    ui_nav.team_sel = s
end
if not ui_nav.native then ui_nav.make_team_sel() end
local team_store = {}   -- [1] T, [2] CT: { state = hidden control, ini = hidden control }
for i, name in ipairs(TEAM_NAMES) do
    local st = left:input_string('profile_' .. name:lower() .. '_state', '', '')
    local ini = left:input_string('profile_' .. name:lower() .. '_ini', '', '')
    st:visible(false)
    ini:visible(false)
    team_store[i] = { state = st, ini = ini }
end
local team_edit       -- the profile the controls hold (1 T, 2 CT); nil until the config is restored
local team_ini = {}   -- the ini text of each profile, as last made
local team_inited = false

function ui_nav.mount()
    if not ui_nav.native or not ui_nav.subtabs then return end
    local ok, err = pcall(ui_nav.subtabs.mount, ui_nav.subtabs)
    if not ok then
        log('native sub-tabs mount failed, keeping top-level tabs: ' .. tostring(err))
        ui_nav.make_team_sel()
        return
    end
    for k = 1, #TARGET_SPECS do
        local hok, sw = pcall(ui_nav.subtabs.header, ui_nav.subtabs, k + 1, TEAM_NAMES[1], TEAM_NAMES[2])
        if hok then
            ui_nav.switches[#ui_nav.switches + 1] = sw
        else
            log('native header switch unavailable, using the Profile list: ' .. tostring(sw))
            break
        end
    end
    if #ui_nav.switches < #TARGET_SPECS then
        ui_nav.make_team_sel()
    end
end

function ui_nav.set_team_ui(i)
    for _, sw in ipairs(ui_nav.switches) do sw.set(i) end
    if ui_nav.team_sel then ui_nav.team_sel:set(i - 1) end
end

function ui_nav.shown_team()
    local cur = team_edit or 1
    for _, sw in ipairs(ui_nav.switches) do
        local v = sw.get()
        if v ~= cur then return v end
    end
    if ui_nav.team_sel then
        local v = ui_nav.team_sel:get() + 1
        if v ~= cur then return v end
        return v
    end
    return cur
end

-- The team you play for: 1 T, 2 CT, nil outside a match or as a spectator.
local function player_team()
    local ok, team = pcall(function()
        local c = entitylist.local_controller()
        return c and c.m_iTeamNum
    end)
    if not ok then return nil end
    return team == 2 and 1 or (team == 3 and 2 or nil)
end

local function esc(s) return (s:gsub('\\', '\\\\'):gsub('\n', '\\n'):gsub('\t', '\\t')) end
local function unesc(s)
    return (s:gsub('\\(.)', function(ch) return ch == 'n' and '\n' or (ch == 't' and '\t' or ch) end))
end

-- Every control of a card that is saved: key -> control. The Advanced card is not in it: it shows one
-- of the profiles, which are saved as text.
local function card_controls(t, out)
    local c = t.ctl
    local p = t.prefix .. '|'
    out[p .. 'enable'] = c.enable
    if c.on then out[p .. 'on'] = c.on end
    if c.same then out[p .. 'same'] = c.same end
    if c.builtin then
        out[p .. 'builtin'] = c.builtin
        out[p .. 'builtin_mat'] = c.builtin_mat
        out[p .. 'builtin_col'] = c.builtin_col
    end
    out[p .. 'shader_name'] = c.shader_name
    out[p .. 'tex0'] = c.tex0
    for i, list in ipairs(c.per_shader) do
        local file = t.list[i] and t.list[i].file or tostring(i)
        for _, q in ipairs(list) do
            local k = ('%s%s|%d|'):format(p, file, q.slot)
            if q.kind == 'value' then
                out[k .. q.comp] = q.ctl
            else
                out[k .. 'col'] = q.col
                if q.on then out[k .. 'on'] = q.on end
            end
        end
    end
end

local function value_text(v)
    local tv = type(v)
    if tv == 'boolean' then return v and 'b1' or 'b0' end
    if tv == 'number' then return 'n' .. string.format('%.6g', v) end   -- a slider's precision: a short export
    if tv == 'string' then return 's' .. v end
    -- color_edit:get() answers a table { r, g, b, a } (0..255), not a color cdata.
    if tv == 'table' and v.r then
        return ('c%d %d %d %d'):format(v.r, v.g, v.b, v.a or 255)
    end
    if tv == 'cdata' then
        local ok, r = pcall(function() return v.r end)
        if ok and r then
            return ('c%d %d %d %d'):format(v.r, v.g, v.b, v.a)
        end
        return 'n' .. tostring(tonumber(v))
    end
    return nil
end

local function text_value(s)
    local kind, rest = s:sub(1, 1), s:sub(2)
    if kind == 'b' then return rest == '1' end
    if kind == 'n' then return tonumber(rest) end
    if kind == 's' then return rest end
    if kind == 'c' then
        local r, g, b, a = rest:match('(%d+) (%d+) (%d+) (%d+)')
        if r then return color(tonumber(r), tonumber(g), tonumber(b), tonumber(a)) end
    end
    return nil
end

-- The 64-bit Overrides mask as text and back (tostring of a uint64 cdata has a ULL suffix).
local function mask_text(m)
    local hi = tonumber(bit.rshift(m, 32))
    local lo = tonumber(bit.band(m, 0xFFFFFFFFULL))
    return hi .. ' ' .. lo
end
local function text_mask(s)
    local hi, lo = s:match('(%d+) (%d+)')
    if not hi then return 0ULL end
    return bit.bor(bit.lshift(0ULL + tonumber(hi), 32), 0ULL + tonumber(lo))
end

-- The controls and the overrides as one text.
local function capture_team()
    flush_weapon()
    flush_charm()
    local lines = {}
    local ctls = {}
    for _, t in ipairs(targets) do
        if not t.virtual then card_controls(t, ctls) end
    end
    for k, ctl in pairs(ctls) do
        local v = value_text(ctl:get())
        if v then lines[#lines + 1] = 'C\t' .. esc(k) .. '\t' .. esc(v) end
    end
    lines[#lines + 1] = 'M\tmode\t' .. mode_ctl:get()
    lines[#lines + 1] = 'M\tmask\t' .. mask_text(ov_ctl:get())
    lines[#lines + 1] = 'M\tedit\t' .. esc(edit_stem)
    for name, text in pairs(profiles) do lines[#lines + 1] = 'P\t' .. esc(name) .. '\t' .. esc(text) end
    for name, text in pairs(parked) do lines[#lines + 1] = 'K\t' .. esc(name) .. '\t' .. esc(text) end
    for name, text in pairs(charm_profiles) do lines[#lines + 1] = 'Q\t' .. esc(name) .. '\t' .. esc(text) end
    table.sort(lines)
    return table.concat(lines, '\n')
end

-- The shader combos follow the file names: the list may have changed since (a new file, "None"
-- put first, which moved every saved combo index by one).
local function sync_shader_combos()
    for _, t in ipairs(targets) do
        if not t.virtual then
            local want = t.ctl.shader_name:get():lower()
            for i, s in ipairs(t.list) do
                if s.file:lower() == want then
                    if t.ctl.shader:get() ~= i - 1 then t.ctl.shader:set(i - 1) end
                    break
                end
            end
        end
    end
end

-- Puts a profile into the controls (set() calls no on_change) and the overrides.
local function apply_team(text)
    local ctls = {}
    for _, t in ipairs(targets) do
        if not t.virtual then card_controls(t, ctls) end
    end
    local new_profiles, new_parked, new_charm = {}, {}, {}
    local mode, mask, edit
    for line in text:gmatch('[^\n]+') do
        local kind, key, val = line:match('^(%a)\t([^\t]*)\t(.*)$')
        if kind == 'C' then
            local ctl = ctls[unesc(key)]
            local v = text_value(unesc(val))
            if ctl and v ~= nil then pcall(ctl.set, ctl, v) end
        elseif kind == 'M' then
            if key == 'mode' then mode = tonumber(val)
            elseif key == 'mask' then mask = text_mask(val)
            elseif key == 'edit' then edit = unesc(val) end
        elseif kind == 'P' then
            new_profiles[unesc(key)] = unesc(val)
        elseif kind == 'K' then
            new_parked[unesc(key)] = unesc(val)
        elseif kind == 'Q' then
            new_charm[unesc(key)] = unesc(val)
        end
    end
    sync_shader_combos()
    for k in pairs(profiles) do profiles[k] = nil end
    for k in pairs(parked) do parked[k] = nil end
    for k, v in pairs(new_profiles) do profiles[k] = v end
    for k, v in pairs(new_parked) do parked[k] = v end
    if mode then mode_ctl:set(mode) end
    if mask then
        ov_ctl:set(mask)
        last_mask = mask
    end
    edit_stem = edit or 'default'
    -- What the Advanced card showed belongs to the other profile: never flushed into this one.
    ovr_shown = nil
    if profiles.default then load_controls(weapon_t, profiles.default, true) end
    rebuild_edit()
    refresh_weapon()
    -- The charm (a profile saved before it existed keeps the charm as it is on screen).
    if next(new_charm) then
        for k in pairs(charm_profiles) do charm_profiles[k] = nil end
        for k, v in pairs(new_charm) do charm_profiles[k] = v end
        charm_shown = nil   -- the controls hold the other profile's: never flushed into this one
        charm_tick()
    end
    -- Same as Weapon mirrors the Override switch (a profile saved before the switch existed has only Override).
    charm_t.ctl.same:set(not charm_t.ctl.enable:get())
end

local function save_team(i)
    local st = capture_team()
    if team_store[i].state:get() ~= st then team_store[i].state:set(st) end
end

-- The profile on screen copied over the other team's (its controls and the ini it makes).
local function copy_to_other_team()
    if not team_inited or not team_edit then return end
    save_team(team_edit)
    local other = #TEAM_NAMES + 1 - team_edit
    team_store[other].state:set(team_store[team_edit].state:get())
    local ini = team_ini[team_edit] or team_store[team_edit].ini:get()
    team_store[other].ini:set(ini)
    team_ini[other] = ini ~= '' and ini or nil
    mark_dirty()   -- the file is the other team's while you play for it
    log(('profile %s copied to %s'):format(TEAM_NAMES[team_edit], TEAM_NAMES[other]))
end

if not ui_nav.native then
    local asking = false
    local function shown() return ready and ui_nav.non_home_visible() end
    local function is_asking() return shown() and asking end
    local b = left:button('profile_copy', 'Copy to the other side', function() asking = true end)
    b:order(0)
    b:visible_if(function() return shown() and not asking end)
    b:tooltip('Copies this profile (every tab, the overrides, the charm) over the other team\'s')
    local q = left:label('Replace the other side\'s profile with this one?')
    q:order(0)
    q:visible_if(is_asking)
    local yes = left:button('profile_copy_yes', 'Confirm copy', function()
        asking = false
        local ok, err = pcall(copy_to_other_team)
        if not ok then log('copy: ' .. tostring(err)) end
    end)
    yes:order(0)
    yes:visible_if(is_asking)
    local no = left:button('profile_copy_no', 'Cancel', function() asking = false end)
    no:order(0)
    no:visible_if(is_asking)
end

-- write_ini's text is the edited profile's: kept for that team, and the file gets the profile of the
-- team you play for (the edited one outside a match, or while the other has never been made).
local function team_output(text)
    if not team_inited or not team_edit then return text end
    team_ini[team_edit] = text
    if team_store[team_edit].ini:get() ~= text then team_store[team_edit].ini:set(text) end
    save_team(team_edit)
    local play = player_team()
    if play and play ~= team_edit and team_ini[play] and team_ini[play] ~= '' then return team_ini[play] end
    return text
end

local last_play
-- Once a frame: the restored config is read once it has settled, then the Profile switch and the team
-- you play for are followed.
local function team_tick()
    if not team_inited then
        if settle_frames <= 30 then return end
        team_inited = true
        team_edit = ui_nav.shown_team()
        ui_nav.set_team_ui(team_edit)
        for i = 1, #TEAM_NAMES do
            local ini = team_store[i].ini:get()
            if ini ~= '' then team_ini[i] = ini end
        end
        local st = team_store[team_edit].state:get()
        if st ~= '' then apply_team(st) else sync_shader_combos() end
        -- A config saved before Same as Weapon existed has only the Override switch: the switch wins.
        charm_t.ctl.same:set(not charm_t.ctl.enable:get())
        mark_dirty()
        return
    end
    local want = ui_nav.shown_team()
    if want ~= team_edit then
        save_team(team_edit)
        local st = team_store[want].state:get()
        -- A profile never made starts as a copy of the one on screen.
        if st ~= '' then apply_team(st) end
        team_edit = want
        ui_nav.set_team_ui(want)
        mark_dirty()
    end
    local play = player_team()
    if play ~= last_play then
        last_play = play
        mark_dirty()
    end
end

local function write_ini()
    local parts = { '; written by WeaponFX - edit from the Nixware menu' }
    flush_weapon()
    for _, t in ipairs(targets) do
        if t.virtual or t.charm then
            -- the Advanced card: its settings are in the profiles; the charm's: below
        elseif t == weapon_t and profiles.default then
            parts[#parts + 1] = profiles.default
        else
            parts[#parts + 1] = build_section(t)
        end
    end
    -- The weapons' own sections: live in Advanced, parked under a name the DLL ignores in Simple.
    local names = {}
    for name in pairs(profiles) do
        if name ~= 'default' then names[#names + 1] = name end
    end
    table.sort(names)
    for _, name in ipairs(names) do
        local text = profiles[name]
        if not is_adv() then
            text = rename_section(text, 'adv_off:' .. name)
        elseif not weapon_t.ctl.enable:get() then
            text = text:gsub('\nmode%s*=%s*%w+', '\nmode   = off', 1)
        end
        parts[#parts + 1] = text
    end
    local gone = {}
    for name in pairs(parked) do gone[#gone + 1] = name end
    table.sort(gone)
    for _, name in ipairs(gone) do parts[#parts + 1] = rename_section(parked[name], 'adv_rm:' .. name) end
    charm_parts(parts)
    local text = table.concat(parts, '\n\n') .. '\n'
    -- Team profiles (below): the text is the edited team's; the file gets the team you play for.
    text = team_output(text)
    local attach_mode = text:match('%[attachments%][^%[]-\nmode%s*=%s*(%w+)')
    attach_live = attach_mode ~= nil and attach_mode ~= 'off'
    for file in text:gmatch('shader%s*=%s*shaders\\([^\r\n]+)') do wanted_prewarm[file] = true end
    if text == last_written then return end
    local f, err = io.open(INI_PATH, 'w')
    if not f then
        log('cannot write ' .. INI_PATH .. ': ' .. tostring(err))
        return
    end
    f:write(text)
    f:close()
    last_written = text
end

-- The controls hold profile `i` (as a click on the Profile switch does).
local function show_team(i)
    if i == team_edit then return end
    save_team(team_edit)
    local st = team_store[i].state:get()
    if st ~= '' then apply_team(st) end
    team_edit = i
    ui_nav.set_team_ui(i)
    mark_dirty()
end

-- Native layout: per-tab "Copy to the other side" on every target page (copies only that tab's
-- settings - for Weapon, also its mode/overrides and Charm - over the other team's).
if ui_nav.native then
    local function line_in_tab(line, prefix)
        if line:sub(2, 2) ~= '\t' then return false end
        local kind = line:sub(1, 1)
        if prefix == 'weapon' then
            if kind == 'M' or kind == 'P' or kind == 'K' or kind == 'Q' then return true end
            if kind == 'C' then
                return line:sub(3, 9) == 'weapon|' or line:sub(3, 8) == 'charm|'
            end
            return false
        end
        return kind == 'C' and line:sub(3, 3 + #prefix) == prefix .. '|'
    end

    local function copy_tab_to_other_team(spec)
        if not team_inited or not team_edit then return end
        save_team(team_edit)
        local other = #TEAM_NAMES + 1 - team_edit
        local src = team_store[team_edit].state:get()
        local dst = team_store[other].state:get()
        if dst == '' then
            team_store[other].state:set(src)
            local ini = team_ini[team_edit] or team_store[team_edit].ini:get()
            team_store[other].ini:set(ini)
            team_ini[other] = ini ~= '' and ini or nil
            mark_dirty()
        else
            local lines = {}
            for line in dst:gmatch('[^\n]+') do
                if not line_in_tab(line, spec.prefix) then lines[#lines + 1] = line end
            end
            for line in src:gmatch('[^\n]+') do
                if line_in_tab(line, spec.prefix) then lines[#lines + 1] = line end
            end
            table.sort(lines)
            team_store[other].state:set(table.concat(lines, '\n'))
            local back = team_edit
            show_team(other)
            dirty = false
            write_ini()
            show_team(back)
            mark_dirty()
        end
        log(('%s (%s) copied to %s'):format(spec.label, TEAM_NAMES[team_edit], TEAM_NAMES[other]))
    end

    for i, spec in ipairs(TARGET_SPECS) do
        local sec = ui_nav.target_secs[i]
        local asking = false
        local function shown() return ready end
        local function is_asking() return shown() and asking end
        local b = sec:button(spec.prefix .. '_copy', 'Copy to the other side', function() asking = true end)
        b:order(-1)
        b:visible_if(function() return shown() and not asking end)
        b:tooltip(spec.prefix == 'weapon'
            and 'Copies the Weapon tab (mode, overrides, charm) over the other team\'s'
            or ('Copies the %s tab over the other team\'s'):format(spec.label))
        local q = sec:label(('Replace the other side\'s %s settings with these?'):format(spec.label))
        q:order(-1)
        q:visible_if(is_asking)
        local yes = sec:button(spec.prefix .. '_copy_yes', 'Confirm copy', function()
            asking = false
            local ok, err = pcall(copy_tab_to_other_team, spec)
            if not ok then log('copy: ' .. tostring(err)) end
        end)
        yes:order(-1)
        yes:visible_if(is_asking)
        local no = sec:button(spec.prefix .. '_copy_no', 'Cancel', function() asking = false end)
        no:order(-1)
        no:visible_if(is_asking)
    end
end

-- Follow the game: the Profile switch moves to the team you play for, and in Advanced the Weapon
-- combo to the override of the weapon in your hands (Global when it has none). Only on a change of
-- team or weapon, so a profile picked by hand stays until the next change.
local follow_ctl = left:checkbox('profile_follow', 'Follow team and weapon', true)
follow_ctl:order(-1)   -- after the Tab selector (same order, made later), above the Profile list
follow_ctl:visible_if(function() return ready and ui_nav.non_home_visible() end)
follow_ctl:tooltip('Picks the profile of your team and, in Advanced, the override of the weapon in your hands')

-- Item definition index -> the section stem (the weapon's model file) in WEAPON_ADV.
local DEF_STEM = {
    [1] = 'weapon_pist_deagle', [2] = 'weapon_pist_elite', [3] = 'weapon_pist_fiveseven', [4] = 'weapon_pist_glock18',
    [7] = 'weapon_rif_ak47', [8] = 'weapon_rif_aug', [9] = 'weapon_snip_awp', [10] = 'weapon_rif_famas',
    [11] = 'weapon_snip_g3sg1', [13] = 'weapon_rif_galilar', [14] = 'weapon_mach_m249', [16] = 'weapon_rif_m4a4',
    [17] = 'weapon_smg_mac10', [19] = 'weapon_smg_p90', [23] = 'weapon_smg_mp5sd', [24] = 'weapon_smg_ump45',
    [25] = 'weapon_shot_xm1014', [26] = 'weapon_smg_bizon', [27] = 'weapon_shot_mag7', [28] = 'weapon_mach_negev',
    [29] = 'weapon_shot_sawedoff', [30] = 'weapon_pist_tec9', [31] = 'weapon_pist_taser', [32] = 'weapon_pist_hkp2000',
    [33] = 'weapon_smg_mp7', [34] = 'weapon_smg_mp9', [35] = 'weapon_shot_nova', [36] = 'weapon_pist_p250',
    [38] = 'weapon_snip_scar20', [39] = 'weapon_rif_sg556', [40] = 'weapon_snip_ssg08',
    [41] = 'weapon_knife', [42] = 'weapon_knife', [59] = 'weapon_knife',
    [43] = 'weapon_flashbang', [44] = 'weapon_hegrenade', [45] = 'weapon_smokegrenade', [46] = 'weapon_molotov',
    [47] = 'weapon_decoy', [48] = 'weapon_incendiarygrenade', [49] = 'weapon_c4',
    [60] = 'weapon_rif_m4a1_silencer', [61] = 'weapon_pist_usp_silencer', [63] = 'weapon_pist_cz75a',
    [64] = 'weapon_pist_revolver',
    [500] = 'weapon_knife_bayonet', [505] = 'weapon_knife_flip', [506] = 'weapon_knife_gut',
    [507] = 'weapon_knife_karambit', [508] = 'weapon_knife_m9_bayonet', [509] = 'weapon_knife_tactical',
    [512] = 'weapon_knife_falchion', [514] = 'weapon_knife_survival_bowie', [515] = 'weapon_knife_butterfly',
    [516] = 'weapon_knife_push', [519] = 'weapon_knife_ursus', [520] = 'weapon_knife_gypsy_jackknife',
    [522] = 'weapon_knife_stiletto', [523] = 'weapon_knife_widowmaker', [525] = 'weapon_knife_skeleton',
}

-- The stem of the weapon in your hands; nil when there is none (dead, not spawned), false when it
-- is not in WEAPON_ADV.
local function held_stem()
    local ok, def = pcall(function()
        local pawn = entitylist.local_pawn()
        local w = pawn and pawn:weapon()
        if not w then return nil end
        return w.m_AttributeManager.m_Item.m_iItemDefinitionIndex
    end)
    if not ok or def == nil then return nil end
    return DEF_STEM[tonumber(def) or -1] or false
end

local follow_team, follow_stem   -- the team and the weapon profile ('default' or a stem) last followed
local function follow_tick()
    if not team_inited or not follow_ctl:get() then return end
    local in_game = false
    pcall(function() in_game = engine.is_in_game() end)
    if not in_game then
        follow_team, follow_stem = nil, nil
        return
    end
    local play = player_team()
    if play and play ~= follow_team then
        follow_team = play
        follow_stem = nil   -- the new profile has its own overrides: pick the weapon again
        if play ~= team_edit then show_team(play) end
    end
    if not is_adv() then
        follow_stem = nil   -- picked again once Advanced is on
        return
    end
    local stem = held_stem()
    if stem == nil then return end
    -- The profile the held weapon uses: a change of weapon or of its override (ticked, unticked).
    local want = (stem and profiles[stem]) and stem or 'default'
    if want == follow_stem then return end
    follow_stem = want
    if want == edit_stem then return end
    for i, s in ipairs(edit_items) do
        if s == want then
            edit_ctl:set(i - 1)
            on_edit()
            break
        end
    end
end


-- Reset: both team profiles, every override and charm setting gone, Simple mode, every shader value
-- back to its default. Which shader each card uses and whether it is enabled stay. Saving the
-- Nixware config afterwards leaves only these clean values in it.
local function reset_card(t)
    for _, list in ipairs(t.ctl.per_shader) do
        for _, p in ipairs(list) do
            if p.kind == 'value' then
                p.ctl:set(p.default or 0)
            elseif p.on then
                p.on:set(false)
                p.col:set(color(255, 255, 255, 255))
            else
                p.col:set(p.default_col)
            end
        end
    end
    t.ctl.tex0:set('')
    if t.ctl.same then t.ctl.same:set(false) end
    if t.ctl.builtin then t.ctl.builtin:set(false) end
end

local function reset_profiles()
    if not team_inited then return log('reset: the settings are still loading, try again in a moment') end
    for _, t in ipairs(targets) do
        if not t.virtual then reset_card(t) end
    end
    charm_t.ctl.same:set(true)   -- Same as Weapon: the charm copies the weapon
    charm_t.ctl.enable:set(false)
    for k in pairs(profiles) do profiles[k] = nil end
    for k in pairs(parked) do parked[k] = nil end
    for k in pairs(charm_profiles) do charm_profiles[k] = nil end
    mode_ctl:set(0)
    ov_ctl:set(0ULL)
    last_mask = 0ULL
    edit_stem = 'default'
    ovr_shown = nil
    charm_shown = nil
    refresh_weapon()
    rebuild_edit()
    charm_tick()
    for i = 1, #TEAM_NAMES do
        team_store[i].state:set('')
        team_store[i].ini:set('')
        team_ini[i] = nil
    end
    dirty = false
    write_ini()   -- the profile on screen is kept for its team; the other starts as a copy of it
    mark_dirty()
    log('profiles reset: both teams, overrides and charm settings cleared, shader values at their defaults')
end

-- Configuration: export / import through the clipboard ----------------------------------
-- The Nixware config keeps a script's values under its file name, so a config made with another
-- copy of the loader (another file name, a friend's) does not reach this one. The export is both team
-- profiles as text - every control, the overrides, the charm settings and the ini each one makes -
-- copied to the clipboard; the import puts them into this loader, whatever its file is called.
pcall(ffi.cdef, [[
int   OpenClipboard(void* owner);
int   CloseClipboard(void);
int   EmptyClipboard(void);
void* GetClipboardData(unsigned format);
void* SetClipboardData(unsigned format, void* mem);
void* GlobalAlloc(unsigned flags, size_t bytes);
void* GlobalLock(void* mem);
int   GlobalUnlock(void* mem);
size_t GlobalSize(void* mem);
void* GlobalFree(void* mem);
]])
local CF_TEXT, GMEM_MOVEABLE = 1, 0x0002
-- The export is one line: "WFX:" + the size before packing + ":" + base64 of both team profiles,
-- packed with Windows' own XPRESS Huffman (ntdll). The ini each profile makes is not in it: the
-- import makes it again from the profile.
local CONFIG_PREFIX = 'WFX:'

pcall(ffi.cdef, [[
long RtlGetCompressionWorkSpaceSize(unsigned short fmt, unsigned long* buf, unsigned long* frag);
long RtlCompressBuffer(unsigned short fmt, const unsigned char* src, unsigned long size, unsigned char* dst, unsigned long cap, unsigned long chunk, unsigned long* out, void* ws);
long RtlDecompressBufferEx(unsigned short fmt, unsigned char* dst, unsigned long cap, const unsigned char* src, unsigned long size, unsigned long* out, void* ws);
]])
local XPRESS_HUFF, ENGINE_MAX = 4, 0x100
local ntdll

local function nt_workspace(fmt)
    local a, b = ffi.new('unsigned long[1]'), ffi.new('unsigned long[1]')
    if ntdll.RtlGetCompressionWorkSpaceSize(fmt, a, b) ~= 0 then error('no compression workspace') end
    return ffi.new('uint8_t[?]', a[0])
end

local function pack(s)
    ntdll = ntdll or ffi.load('ntdll')
    local cap = #s + 4096
    local dst = ffi.new('uint8_t[?]', cap)
    local n = ffi.new('unsigned long[1]')
    local st = ntdll.RtlCompressBuffer(XPRESS_HUFF + ENGINE_MAX, s, #s, dst, cap, 4096, n, nt_workspace(XPRESS_HUFF + ENGINE_MAX))
    if st ~= 0 then error(('compression failed (0x%08X)'):format(st % 0x100000000)) end
    return ffi.string(dst, n[0])
end

local function unpack_text(s, size)
    ntdll = ntdll or ffi.load('ntdll')
    if not size or size <= 0 or size > 64 * 1024 * 1024 then error('bad size') end
    local dst = ffi.new('uint8_t[?]', size)
    local n = ffi.new('unsigned long[1]')
    local st = ntdll.RtlDecompressBufferEx(XPRESS_HUFF, dst, size, s, #s, n, nt_workspace(XPRESS_HUFF))
    if st ~= 0 then error(('the configuration is damaged (0x%08X)'):format(st % 0x100000000)) end
    return ffi.string(dst, n[0])
end

local B64 = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/'
local B64_DEC = {}
for i = 1, 64 do B64_DEC[B64:byte(i)] = i - 1 end

local function b64_encode(s)
    local out = {}
    for i = 1, #s, 3 do
        local a, b, c = s:byte(i, i + 2)
        local v = a * 65536 + (b or 0) * 256 + (c or 0)
        local q1, q2 = bit.rshift(v, 18), bit.band(bit.rshift(v, 12), 63)
        local q3, q4 = bit.band(bit.rshift(v, 6), 63), bit.band(v, 63)
        out[#out + 1] = B64:sub(q1 + 1, q1 + 1) .. B64:sub(q2 + 1, q2 + 1)
            .. (b and B64:sub(q3 + 1, q3 + 1) or '=') .. (c and B64:sub(q4 + 1, q4 + 1) or '=')
    end
    return table.concat(out)
end

local function b64_decode(s)
    s = s:gsub('[^%w%+/=]', '')   -- line breaks a chat or an editor may have put in
    local out = {}
    for i = 1, #s, 4 do
        local c1, c2, c3, c4 = s:byte(i, i + 3)
        local v = bit.lshift(B64_DEC[c1] or 0, 18) + bit.lshift(B64_DEC[c2] or 0, 12)
            + bit.lshift(B64_DEC[c3] or 0, 6) + (B64_DEC[c4] or 0)
        out[#out + 1] = string.char(bit.rshift(v, 16))
        if c3 and c3 ~= 61 then out[#out + 1] = string.char(bit.band(bit.rshift(v, 8), 255)) end
        if c4 and c4 ~= 61 then out[#out + 1] = string.char(bit.band(v, 255)) end
    end
    return table.concat(out)
end

local function clipboard_set(text)
    if C.OpenClipboard(nil) == 0 then return false, 'the clipboard is busy' end
    local ok, err = pcall(function()
        C.EmptyClipboard()
        local mem = C.GlobalAlloc(GMEM_MOVEABLE, #text + 1)
        if mem == nil then error('out of memory') end
        local p = C.GlobalLock(mem)
        if p == nil then C.GlobalFree(mem) error('cannot lock memory') end
        ffi.copy(p, text, #text + 1)
        C.GlobalUnlock(mem)
        -- The clipboard owns the memory from here on; freed only if it was not taken.
        if C.SetClipboardData(CF_TEXT, mem) == nil then C.GlobalFree(mem) error('the clipboard refused the text') end
    end)
    C.CloseClipboard()
    return ok, err
end

local function clipboard_get()
    if C.OpenClipboard(nil) == 0 then return nil, 'the clipboard is busy' end
    local ok, text = pcall(function()
        local mem = C.GetClipboardData(CF_TEXT)
        if mem == nil then return nil end
        local p = C.GlobalLock(mem)
        if p == nil then return nil end
        local size = tonumber(C.GlobalSize(mem))
        local s = ffi.string(p)   -- up to the NUL the text ends with
        if #s > size then s = s:sub(1, size) end
        C.GlobalUnlock(mem)
        return s
    end)
    C.CloseClipboard()
    if not ok then return nil, text end
    return text
end

local function export_config()
    if not team_inited then return log('export: the settings are still loading, try again in a moment') end
    save_team(team_edit)
    local lines = {}
    for i, name in ipairs(TEAM_NAMES) do lines[#lines + 1] = name .. '\t' .. esc(team_store[i].state:get()) end
    local raw = table.concat(lines, '\n')
    local text = CONFIG_PREFIX .. #raw .. ':' .. b64_encode(pack(raw))
    local ok, err = clipboard_set(text)
    log(ok and ('configuration copied to the clipboard (both team profiles, %d characters)'):format(#text) or ('export: ' .. tostring(err)))
    if ok and notify and notify.show then pcall(notify.show, 'WeaponFX', 'Configuration copied to the clipboard') end
end

local function import_config()
    if not team_inited then return log('import: the settings are still loading, try again in a moment') end
    local text, err = clipboard_get()
    if not text then return log('import: nothing in the clipboard' .. (err and (' (' .. tostring(err) .. ')') or '')) end
    local size, body = text:match('WFX:(%d+):([%w%+/=%s]+)')
    if not size then return log('import: the clipboard holds no WeaponFX configuration') end
    local raw = unpack_text(b64_decode(body), tonumber(size))
    local got = {}
    for line in raw:gmatch('[^\n]+') do
        local team, val = line:match('^(%a+)\t(.*)$')
        local i = team == 'T' and 1 or (team == 'CT' and 2 or nil)
        if i then got[i] = unesc(val) end
    end
    if not next(got) then return log('import: the configuration in the clipboard is empty') end
    local back = team_edit
    for i = 1, #TEAM_NAMES do
        if got[i] then team_store[i].state:set(got[i]) end
    end
    -- Each profile on screen once, so its ini is made again from it (the export carries none). The
    -- one on screen first: switching away saves the controls into it, which must be the imported.
    local order = { back }
    for i = 1, #TEAM_NAMES do
        if i ~= back then order[#order + 1] = i end
    end
    for _, i in ipairs(order) do
        if got[i] then
            if i == team_edit then
                if got[i] ~= '' then apply_team(got[i]) end
            else
                show_team(i)
            end
            dirty = false
            write_ini()
        end
    end
    show_team(back)
    mark_dirty()
    log('configuration imported from the clipboard - save the Nixware config to keep it')
    if notify and notify.show then pcall(notify.show, 'WeaponFX', 'Configuration imported') end
end

do
    local function on_home() return ready and ui_nav.page_visible(0) end
    local card = right:header('config_card', 'Configuration')
    card:visible_if(on_home)
    local imp = card:button('config_import', 'Import from clipboard', function()
        local ok, err = pcall(import_config)
        if not ok then log('import: ' .. tostring(err)) end
    end)
    imp:tooltip('Both team profiles (every tab, the overrides, the charm) from a configuration copied with Export')
    local exp = card:button('config_export', 'Export to clipboard', function()
        local ok, err = pcall(export_config)
        if not ok then log('export: ' .. tostring(err)) end
    end)
    exp:tooltip('Copies both team profiles to the clipboard, to paste into another copy of the loader or share')
    -- Reset, with a confirmation: it clears both profiles.
    local asking = false
    local function is_asking() return on_home() and asking end
    local b = card:button('reset_profiles', 'Reset profiles', function() asking = true end)
    b:visible_if(function() return not asking end)
    b:tooltip('Clears both team profiles, every override and charm setting, and puts every shader value back to its default')
    card:label('Reset both profiles? This cannot be undone once the config is saved.'):visible_if(is_asking)
    card:button('reset_profiles_yes', 'Confirm reset', function()
        asking = false
        local ok, err = pcall(reset_profiles)
        if not ok then log('reset: ' .. tostring(err)) end
    end):visible_if(is_asking)
    card:button('reset_profiles_no', 'Cancel', function() asking = false end):visible_if(is_asking)
end


-- DLL -----------------------------------------------------------------------

local load_failed = false
local next_try = 0
local frames = 0

-- The module this script loaded. A module already there when the script starts belongs to the
-- previous run, which stopped it on unload: it frees itself a moment later, so nothing may call into
-- it, and LoadLibrary on it would only raise its count and keep a dead copy mapped.
local own_module
local waiting_since

-- Assigned below: drops the function pointers taken from a module that is gone.
local reset_dll_fns = function() end

local function module_handle()
    if own_module == nil then return nil end
    local h = C.GetModuleHandleA(DLL_NAME)
    if h == nil or h ~= own_module then
        own_module = nil
        reset_dll_fns()
        return nil
    end
    return h
end

local function load_dll()
    if no_insecure then
        load_failed = true
        log('CS2 was not started with -insecure: the DLL cannot load. Add -insecure to the launch options and restart the game.')
        return
    end
    if C.GetModuleHandleA(OTHER_DLL_NAME) ~= nil then
        load_failed = true
        log(OTHER_DLL_NAME .. ' (the other WeaponFX loader) is loaded - unload that script first, then reload this one')
        return
    end
    if C.GetModuleHandleA(DLL_NAME) ~= nil then
        -- The previous run's copy is still unloading: load ours once it is gone.
        local now = os.clock()
        waiting_since = waiting_since or now
        if now - waiting_since > 15 then
            load_failed = true
            log(DLL_NAME .. ' from the previous run did not unload in 15 s - restart the game')
        end
        return
    end
    waiting_since = nil
    write_ini()
    local h = C.LoadLibraryA(DLL_PATH)
    if h == nil then
        local err = C.GetLastError()
        load_failed = true
        local hint = err == 126 and (file_exists(DLL_PATH) and ' (missing dependency)' or ' (file not found)') or ''
        log(('LoadLibrary failed for "%s", error %d%s'):format(DLL_PATH, err, hint))
        return
    end
    own_module = h
    if C.GetModuleHandleA(DLL_NAME) == nil then
        -- LoadLibraryA said yes, but nothing was loaded: CS2's module protection answers with an
        -- empty region instead of the image when the game was not started with -insecure.
        load_failed = true
        no_insecure = true
        log(DLL_NAME .. ' was NOT loaded: LoadLibrary succeeded but no module is there. Start CS2 with -insecure (Steam launch options), then reload this script.')
    end
end

-- Warm-up: the DLL compiles these in the background, so a swap to a weapon with a shader of its own
-- finds it ready instead of compiling it (up to seconds) while the old weapon's effect is still on.
local prewarm_fn
local prewarmed = {}
local function prewarm_shaders()
    if prewarm_fn == nil then
        local h = module_handle()
        if not h then return end
        local p = C.GetProcAddress(h, 'WfxPrecompile')
        prewarm_fn = p ~= nil and ffi.cast('void(*)(const char*)', p) or false
    end
    if not prewarm_fn then return end
    for file in pairs(wanted_prewarm) do
        if not prewarmed[file] then
            prewarmed[file] = true
            prewarm_fn(DATA_DIR .. '\\shaders\\' .. file)
        end
    end
end

local function stop_dll()
    local h = module_handle()
    if not h then return false end
    local stop = C.GetProcAddress(h, 'WfxStop')
    if stop == nil then return false end
    ffi.cast('void(*)(void)', stop)()
    return true
end

-- Attachments ---------------------------------------------------------------
-- The DLL tells the local player's attachments from everyone else's by entity index:
-- what the local pawn owns (the weapons and grenades on its body, the one in its hand).
-- Sent a few times a second while the Attachments tab is enabled, an empty list otherwise.

local ATTACH_TARGET = #TARGET_SPECS
local attach_fn
local attach_sent_empty = false
local next_attach = 0
local attach_buf = ffi.new('uint32_t[64]')

-- From the written file, not the card: the card shows the profile being edited, and switching the
-- Profile to the other team (attachments off there) took the attachments' chams off the team you
-- play for (2026-12-02).
local function attach_enabled()
    if attach_live ~= nil then return attach_live end
    local t = targets[ATTACH_TARGET]
    return t ~= nil and t.ctl.enable:get()
end

local function send_attachments(indices)
    if not attach_fn then
        local h = module_handle()
        if not h then return end
        local p = C.GetProcAddress(h, 'WfxSetAttachments')
        if p == nil then attach_fn = false else attach_fn = ffi.cast('void(*)(const uint32_t*, int)', p) end
    end
    if not attach_fn then return end
    local n = math.min(#indices, 64)
    for i = 1, n do attach_buf[i - 1] = indices[i] end
    attach_fn(attach_buf, n)
end

-- Every frame: whether the draws with the weapon's marker are the attachments' (third person,
-- no viewmodel) or the viewmodel's weapon. Only while the Attachments tab is on.
local third_fn
local progress_fn   -- WfxPrewarmProgress, nil until looked up, false when the DLL has none

-- WfxSetViewmodelOwner: fn nil until looked up, false when the DLL has none; sent = last value.
-- third_sent: the last third-person flag sent (a field, not a local: the chunk is at 200 locals).
local vm_owner = {}

-- General tab, under Follow team and weapon (same order, made later). On: nothing that is not yours
-- gets an effect - a picked-up gun (first owned by someone else, in hands or on your body) and the
-- viewmodel of the player you spectate. Off: they are drawn with your settings, as before.
vm_owner.only_own = left:checkbox('only_own_items', 'Only own items', true)
vm_owner.only_own:order(-1)
vm_owner.only_own:visible_if(function() return ready and ui_nav.non_home_visible() end)
vm_owner.only_own:tooltip('No effect on picked-up guns (first owned by another player) or on the viewmodel of the player you spectate')

-- All controls are created: turn the page tabs into sidebar sub-tabs and attach the T | CT switches.
ui_nav.mount()

reset_dll_fns = function()
    prewarm_fn, attach_fn, third_fn, progress_fn = nil, nil, nil, nil
    vm_owner.fn, vm_owner.sent = nil, nil
    prewarmed = {}
end
local function send_third_person()
    if third_fn == nil then
        local h = module_handle()
        if not h then return end
        local p = C.GetProcAddress(h, 'WfxSetThirdPerson')
        third_fn = p ~= nil and ffi.cast('void(*)(int)', p) or false
    end
    if not third_fn then return end
    local on = attach_enabled() and engine.is_in_game() and camera.is_thirdperson() == true
    if on ~= vm_owner.third_sent then
        vm_owner.third_sent = on
        third_fn(on and 1 or 0)
    end
end

-- Every frame: whether the viewmodel on screen is the local player's. Dead or not playing, the
-- viewmodel is the spectated player's: the DLL leaves it as the game draws it.
-- First owned by someone else: picked up, its original owner is not the local SteamID. m_steamID
-- reads as a rounded number (past 2^53); high * 2^32 + low rounds the same way, so the two compare.
-- 0 (no original owner recorded) counts as one's own.
function vm_owner.foreign(w)
    if not vm_owner.only_own:get() then return false end
    local ok, r = pcall(function()
        local lo, hi = w.m_OriginalOwnerXuidLow or 0, w.m_OriginalOwnerXuidHigh or 0
        if lo == 0 and hi == 0 then return false end
        local c = entitylist.local_controller()
        local me = c and c.m_steamID
        if not me or me == 0 then return false end
        return hi * 4294967296 + lo ~= me
    end)
    return ok and r == true
end

function vm_owner.send()
    if vm_owner.fn == nil then
        local h = module_handle()
        if not h then return end
        local p = C.GetProcAddress(h, 'WfxSetViewmodelOwner')
        vm_owner.fn = p ~= nil and ffi.cast('void(*)(int)', p) or false
    end
    if not vm_owner.fn then return end
    local pawn = engine.is_in_game() and entitylist.local_pawn()
    local alive = pawn ~= nil and pawn ~= false and pawn:is_alive() == true
    -- 1 own, 0 someone else's viewmodel (spectating), 2 own viewmodel with a picked-up gun
    local own = 1
    if engine.is_in_game() then
        if not alive then own = vm_owner.only_own:get() and 0 or 1
        else
            local w = pawn:weapon()
            if w and vm_owner.foreign(w) then own = 2 end
        end
    end
    if own ~= vm_owner.sent then
        vm_owner.sent = own
        vm_owner.fn(own)
    end
end

local function update_attachments()
    vm_owner.send()
    send_third_person()
    local now = os.clock()
    if now < next_attach then return end
    next_attach = now + 0.25
    if not attach_enabled() or not engine.is_in_game() then
        if not attach_sent_empty then
            send_attachments({})
            attach_sent_empty = true
        end
        return
    end
    attach_sent_empty = false
    local indices, seen = {}, {}
    local pawn = entitylist.local_pawn()
    -- A dead pawn's weapons lie on the ground and may still be listed (death cam is third person),
    -- and a weapon just dropped stays in the list for a moment: such a world item on the floor got
    -- the attachments' chams, whole or in parts (2026-12-02: two SSGs on the ground). Only weapons
    -- that still have an owner go.
    if pawn and pawn:is_alive() then
        local list = pawn:weapons() or {}
        local active = pawn:weapon()
        if active then list[#list + 1] = active end
        for _, w in ipairs(list) do
            local owned_ok, owner = pcall(function() return w.m_hOwnerEntity end)
            -- The full handle (index | serial << 15): the DLL then matches the serial too, so an
            -- entity that took over a dropped weapon's index is not taken for ours.
            local hok, h = pcall(function() return tonumber(w:handle()) end)
            -- A picked-up gun (first owned by someone else) is not one's own attachment either.
            local i = (not owned_ok or owner ~= nil) and not vm_owner.foreign(w) and (hok and h or w:index()) or nil
            if i and not seen[i] then
                seen[i] = true
                indices[#indices + 1] = i
            end
        end
    end
    send_attachments(indices)
end

-- On-screen outdated DLL warning --------------------------------------------

local NOTICE_SHADOW = color(0, 0, 0, 210)
local NOTICE_TITLE  = color(255, 195, 65)
local NOTICE_HINT   = color(220, 220, 220)
local NOTICE_RED    = color(255, 50, 50)

-- Shader warm-up: the DLL compiles the shaders the ini names in the background; frames may dip
-- while it does. A bar at the top of the screen while it runs, a notification when it starts
-- and when it is over.
local warm_left, warm_done, warm_total, warm_file = 0, 0, 0, ''
local warm_d, warm_t = ffi.new('int[1]'), ffi.new('int[1]')
local warm_name = ffi.new('char[260]')
local function poll_prewarm()
    if progress_fn == nil then
        local h = module_handle()
        if not h then return end
        local p = C.GetProcAddress(h, 'WfxPrewarmProgress')
        progress_fn = p ~= nil and ffi.cast('int(*)(int*, int*, char*, unsigned)', p) or false
    end
    if not progress_fn then return end
    local left = progress_fn(warm_d, warm_t, warm_name, 260)
    local was = warm_left
    warm_left, warm_done, warm_total = left, warm_d[0], warm_t[0]
    local file = ffi.string(warm_name):match('([^\\/]+)%.hlsl$')
    if file then warm_file = file end
    if notify and notify.show then
        if was == 0 and left > 0 then
            pcall(notify.show, 'WeaponFX', ('Warming up %d shader%s - FPS may dip for a moment'):format(warm_total, warm_total == 1 and '' or 's'))
        elseif was > 0 and left == 0 then
            pcall(notify.show, 'WeaponFX', 'Shaders are ready')
        end
    end
end

local WARM_BG   = color(0, 0, 0, 170)
local WARM_FILL = color(255, 170, 60, 230)
local function draw_prewarm()
    if warm_left <= 0 or warm_total <= 0 then return end
    local scr = render.screen_size()
    local text = ('WeaponFX: warming up shaders %d/%d%s'):format(math.min(warm_done + 1, warm_total), warm_total,
        warm_file ~= '' and ('  (' .. warm_file .. ')') or '')
    local size = render.calc_text_size(text, 15)
    local w = math.max(size.x + 24, 260)
    local x = math.floor(scr.x * 0.5 - w * 0.5)
    local y = math.floor(scr.y - 170)   -- above the health and ammo bar
    render.rect_filled(vector2d(x, y), vector2d(x + w, y + 34), WARM_BG, 6)
    render.text(text, vector2d(math.floor(scr.x * 0.5 - size.x * 0.5), y + 5), NOTICE_HINT, 15)
    local frac = warm_done / warm_total
    render.rect_filled(vector2d(x + 8, y + 26), vector2d(x + w - 8, y + 29), color(255, 255, 255, 40), 2)
    render.rect_filled(vector2d(x + 8, y + 26), vector2d(x + 8 + math.floor((w - 16) * frac), y + 29), WARM_FILL, 2)
end

local function draw_insecure_notice()
    if not no_insecure then return end
    local scr = render.screen_size()
    local line1 = 'WeaponFX: start CS2 with -insecure'
    local line2 = 'Steam -> CS2 -> Properties -> Launch options: add -insecure, then restart the game'
    local s1, s2 = 28, 17
    local w1 = render.calc_text_size(line1, s1).x
    local w2 = render.calc_text_size(line2, s2).x
    local x1 = math.floor(scr.x * 0.5 - w1 * 0.5)
    local x2 = math.floor(scr.x * 0.5 - w2 * 0.5)
    local y1, y2 = 110, 110 + s1 + 6
    render.text(line1, vector2d(x1 + 2, y1 + 2), NOTICE_SHADOW, s1)
    render.text(line1, vector2d(x1, y1), NOTICE_RED, s1)
    render.text(line2, vector2d(x2 + 1, y2 + 1), NOTICE_SHADOW, s2)
    render.text(line2, vector2d(x2, y2), NOTICE_HINT, s2)
end

local function draw_outdated_notice()
    if not ready or dll_state ~= 'outdated' then return end
    if not show_outdated_notice or not show_outdated_notice:get() then return end
    local scr = render.screen_size()
    local x = math.floor(scr.x * 0.5 - 210)
    local y = no_insecure and 180 or 110   -- under the -insecure notice
    local line1 = 'WeaponFX: WeaponFX.dll is outdated - update it in WeaponFX -> Home'
    local line2 = 'Hide this notice: WeaponFX -> Home -> Outdated DLL notice'
    render.text(line1, vector2d(x + 1, y + 1), NOTICE_SHADOW)
    render.text(line1, vector2d(x, y), NOTICE_TITLE)
    render.text(line2, vector2d(x + 1, y + 19), NOTICE_SHADOW)
    render.text(line2, vector2d(x, y + 18), NOTICE_HINT)
end

-- Callbacks -----------------------------------------------------------------

events.render(function()
    local ok, err = pcall(function()
        weapon_tick()
        charm_tick()
        team_tick()
        follow_tick()
        if dirty then
            dirty = false
            write_ini()
        end
        if not ready then
            -- Let a few frames draw the "Checking for updates..." text first: the check
            -- blocks the render thread for up to a few seconds on a bad network.
            frames = frames + 1
            if frames < 3 then return end
            pcall(check_for_update)
            ready = true
        end
        draw_outdated_notice()
        draw_insecure_notice()
        poll_new_shaders()
        if module_handle() then
            update_attachments()
            prewarm_shaders()
            poll_prewarm()
        else
            warm_left = 0
        end
        draw_prewarm()
        local now = os.clock()
        if now < next_try then return end
        next_try = now + 1
        if not module_handle() and not load_failed then
            load_dll()
        end
    end)
    if not ok then log(tostring(err)) end
end)

events.shutdown(function()
    if shader_watch_handle ~= nil then
        pcall(C.FindCloseChangeNotification, shader_watch_handle)
        shader_watch_handle = nil
    end
    pcall(stop_dll)
end)

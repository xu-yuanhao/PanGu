// PanGu native bridge. Evaluated inside a fresh QuickJS realm per call.
// Source is compiled with AsyncFunction so it has no access to host locals.
function atob(data) {
    const alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    let bits = 0, acc = 0, result = "";
    for (const ch of data.replace(/=+$/, "")) {
        const n = alphabet.indexOf(ch);
        if (n < 0) throw new Error("Invalid image data");
        acc = (acc << 6) | n;
        bits += 6;
        if (bits >= 8) result += String.fromCharCode((acc >> (bits -= 8)) & 255);
    }
    return result;
}
return function start(native, inputJson, toolsJson, storeJson, search) {
    "use strict";
    const input = JSON.parse(inputJson);
    const previous = search ? undefined : native(-3,"read",undefined);
    const fingerprint="__PANGU_VM_SHA256__";
    const journal = previous === undefined ? null :
        previous ? JSON.parse(previous) : {version:2,fingerprint,source:input.code,
            seed:native(-4,"seed",undefined),startedAt:Date.now(),models:!!native(-2,"models",undefined),
            toolsJson,storeJson,log:[]};
    if (journal) {
        if (journal.version===2 && (journal.fingerprint!==fingerprint ||
            journal.source!==input.code || !Number.isSafeInteger(journal.startedAt) ||
            !Number.isInteger(journal.seed) || (journal.seed>>>0)!==journal.seed))
            throw Error("Code Mode replay fingerprint or input changed");
        if (![1,2].includes(journal.version) || !Array.isArray(journal.log) ||
            typeof journal.toolsJson!=="string" || typeof journal.storeJson!=="string")
            throw Error("Unsupported replay journal");
        if (!previous) native(-3,"write",JSON.stringify(journal));
        toolsJson=journal.toolsJson;
        storeJson=journal.storeJson;
    }
    const tools = JSON.parse(toolsJson);
    const stringify = JSON.stringify, parse = JSON.parse;
    const now = Date.now.bind(Date);
    const began = now();
    // Keep wall-clock accounting independent of observations made by the script.
    let cursor=0, dirty=false, mismatch=false;
    let markCall, delivered, catalogRead;
    if (journal?.version===2) {
        let clock=journal.startedAt, state=journal.seed;
        const RealDate=Date;
        function VirtualDate(...args) {
            if (!new.target) return new RealDate(clock).toString();
            return Reflect.construct(RealDate,args.length ? args : [clock],new.target);
        }
        VirtualDate.prototype=RealDate.prototype;
        VirtualDate.prototype.constructor=VirtualDate;
        Object.defineProperties(VirtualDate,{
            now:{value:()=>clock},parse:{value:RealDate.parse},UTC:{value:RealDate.UTC},
            name:{value:"Date"},length:{value:7}
        });
        globalThis.Date=VirtualDate;
        delete globalThis.WeakRef;
        delete globalThis.FinalizationRegistry;
        // Pi runtime/vm.ts mulberry32, two draws for a 53-bit fraction.
        const draw=()=>{
            state=(state+0x6d2b79f5)>>>0;
            let v=Math.imul(state^(state>>>15),1|state);
            v=(v+Math.imul(v^(v>>>7),61|v))^v;
            return (v^(v>>>14))>>>0;
        };
        Math.random=()=>((draw()>>>5)*67108864+(draw()>>>6))/9007199254740992;
        const observe=(key,make)=>{
            if (!mismatch && cursor===journal.log.length) {
                journal.log.push([key,make()]);
                dirty=true;
            }
            const entry=journal.log[cursor++];
            if (mismatch || !entry || entry[0]!==key) {
                mismatch=true;
                throw Error("Replay observation mismatch");
            }
            return entry[1];
        };
        markCall=id=>observe("call:"+id,()=>0);
        delivered=id=>{
            clock=observe("time:"+id,()=>Math.max(clock,now()));
            if (!Number.isSafeInteger(clock)) throw Error("Invalid replay clock");
        };
        catalogRead=(name,args,read)=>observe(stringify([name,args]),read);
    } else if (journal) {
        // Legacy snapshots recorded individual reads before each call.
        const random=Math.random;
        const observe=(kind,read)=>{
            if (mismatch) throw Error("Replay observation mismatch");
            if (cursor===journal.log.length) {
                journal.log[cursor]=[kind,read()];
                dirty=true;
            }
            const entry=journal.log[cursor++];
            if (!entry || entry[0]!==kind || typeof entry[1]!=="number") {
                mismatch=true;
                throw Error("Replay observation mismatch");
            }
            return entry[1];
        };
        markCall=id=>observe("call:"+id,()=>0);
        Date.now=()=>observe("time",now);
        Math.random=()=>observe("random",random);
    }
    for (const t of tools) t.jsName = toCodemodeIdentifier(t.name);
    const output = [], calls = [], nested = [];
    let generatedImages=0, reply, finished = false, vm;
    function rank(query, limit, candidates, schema) {
        if (typeof query !== "string") throw new Error("Expected a search query");
        if (!Number.isInteger(limit) || limit <= 0) throw new Error("limit must be a positive integer");
        return rankDocuments(query, candidates.map(t => ({
            name:t.name, text:schema ? searchText(t) : [t.name,t.name.replaceAll("_"," "),t.description,t.namespace || ""].join(" ")
        })), limit).map(name => candidates.find(t => t.name === name));
    }
    if (search) {
        if (!input.query.trim()) throw new Error("query must not be empty");
        const matches = rank(input.query, input.limit ?? 8, tools.filter(t => t.deferred), true);
        const loaded = matches.map(t => t.name);
        const text = loaded.length ? "Loaded "+loaded.length+" tool"+(loaded.length===1?"":"s")+
            ". They are available from your next call:\n"+matches.map(t=>"- "+t.name+": "+t.description.trim().split(/\r?\n/)[0]).join("\n")
            : "No matching tools found.";
        return () => stringify({ok:true,content:[{type:"text",text}],details:{loaded}});
    }
    const {code,options} = parseCodemodeSource(input.code);
    let timeout=options.timeoutMs || 0;
    if (timeout && journal?.version===2) {
        timeout-=Math.max(0,began-journal.startedAt);
        if (timeout<=0) throw Error("Script timed out");
    }
    native(0,"timeout",String(timeout));
    function discover(name,args) {
        if (name.startsWith("models.")) {
            const [type,provider,id]=args;
            if (!["chat","classifier","image"].includes(type)) throw Error("Invalid model type");
            if (provider!=null && typeof provider!=="string") throw Error("provider must be a string");
            const single=name==="models.getModelOfType";
            if (single && (typeof provider!=="string" || typeof id!=="string"))
                throw Error("models.getModelOfType(type, provider, id) expects three strings");
            const read=()=>parse(native(-2,name,name==="models.getAvailableOfType"))
                .filter(m=>m.type===type && (provider==null || m.provider===provider));
            const resolve=()=>{
                const items=read();
                return single ? items.find(m=>m.id===id) ?? null : items;
            };
            return (catalogRead ? catalogRead(name,args,resolve) : resolve()) ?? undefined;
        }
        const [query,opts] = args;
        if (typeof query !== "string") throw new Error(name+" expects a string");
        if (name==="describeTool") return tools.find(t=>t.name===query || t.jsName===query)?.description;
        if (name==="describeNamespace") {
            const members=tools.filter(t=>t.namespace===query);
            return members.length ? {name:query,tools:members.map(t=>t.jsName)} : undefined;
        }
        const ns=opts?.namespace;
        if (ns!=null && typeof ns!=="string") throw new Error("namespace must be a string");
        return rank(query,opts?.limit ?? 8,tools.filter(t=>ns==null || t.namespace===ns),false)
            .map(t=>({name:t.jsName,description:t.description}));
    }
    const concurrent=native(-5,"concurrent",undefined);
    const pending=new Map(), ready=new Map();
    function bridge(kind,a,b,c) {
        if (finished) return;
        if (kind==="global" && (b==="models.classify" || b==="models.generateImages")) {
            const [model,context]=parse(c);
            const type=b==="models.classify" ? "classifier" : "image";
            if (!model || typeof model.provider!=="string" || typeof model.id!=="string" ||
                !discover("models.getModelOfType",[type,model.provider,model.id])) {
                vm.settle(a,false,b+"() expects a known "+type+" model");
                return;
            }
            kind="tool";
            b="pangu.codemode."+b;
            c=stringify({model,context:context ?? null});
        }
        if (kind==="output") {
            output.push(a==="image" ? {type:"image",data:b,mimeType:c} : {type:"text",text:b,console:a==="console"});
        } else if (kind==="done") {
            if (journal && (mismatch || cursor!==journal.log.length)) {
                finished=true;
                reply=stringify({ok:false,content:[{type:"text",text:"Replay observation mismatch"}]});
                return;
            }
            finished=true;
            const result=a ? {ok:true,value:b===undefined ? undefined : parse(b),output}
                           : {ok:false,error:{kind:"script",...parse(b)},output};
            const wallMs=now()-began;
            formatResult(result,{generatedImages,wallMs,calls,maxOutputTokens:options.maxOutputTokens ?? DEFAULT_MAX_OUTPUT_TOKENS,
                limits:{maxBytes:51200,maxLines:2000},write:async(name,data)=>{
                    const path=native(-1,name,typeof data==="string" ? data : data.buffer);
                    return path ? {path} : {error:path===undefined ? "No output file service configured" : "Output write failed"};
                }})
                .then(({content,fullOutputPath})=>{
                    const writes=a ? parse(c || "[]") : [];
                    const store=writes.length ? parse(storeJson) : undefined;
                    for (const [k,v] of writes) {
                        if (v===undefined) delete store[k];
                        else Object.defineProperty(store,k,{value:v,enumerable:true,configurable:true});
                    }
                    content=joinAdjacentText(content);
                    reply=stringify({ok:a,content,details:{calls,wallMs,fullOutputPath},nested:{calls:nested},store});
                },error=>{reply=stringify({ok:false,content:[{type:"text",text:String(error)}]});});
        } else if (kind==="global") {
            try { vm.settle(a,true,stringify(discover(b,parse(c)))); }
            catch (e) { vm.settle(a,false,e.message); }
        } else {
            const start=now();
            const args=c===undefined ? "{}" : c;
            if (markCall) markCall(a);
            if (dirty) {
                native(-3,"write",stringify(journal));
                dirty=false;
            }
            const row={id:a,name:b,args,status:"cancelled"};
            calls.push(row);
            nested.push({id:a,name:b,arguments:parse(args)});
            const raw=native(a,b,args);
            const call={a,b,row,start};
            if (concurrent) pending.set("c"+a,call);
            else settle(call,parse(raw));
        }
    }
    function settle({a,b,row,start},r) {
        if (delivered) {
            delivered(a);
            if (dirty) {
                native(-3,"write",stringify(journal));
                dirty=false;
            }
        }
        if (b==="pangu.codemode.models.generateImages" && Array.isArray(r.structured?.output))
            generatedImages+=r.structured.output.filter(v=>v?.type==="image").length;
        row.durationMs=now()-start;
        row.status=r.error?"error":"ok";
        if (r.error) row.error=r.text || ("Tool "+b+" failed");
        vm.settle(a,!r.error,r.error ? row.error : stringify("structured" in r ? r.structured : r.text));
    }
    function advance() {
        // Cached completions may arrive in issue order. Replay by journal key.
        const expected=journal?.version===2 ? journal.log[cursor]?.[0] : undefined;
        const key=expected===undefined ? undefined : "c"+expected.slice(5);
        if (key!==undefined && (!expected.startsWith("time:") || !pending.has(key)))
            throw Error("Replay delivery mismatch");
        if (!ready.size || (key!==undefined && !ready.has(key))) {
            const pair=native(-6,"next",undefined);
            if (!pair) return;
            if (!pending.has(pair[0]) || ready.has(pair[0])) throw Error("Unexpected nested result");
            ready.set(pair[0],pair[1]);
        }
        const selected=key ?? ready.keys().next().value;
        if (!ready.has(selected)) return;
        const call=pending.get(selected), raw=ready.get(selected);
        ready.delete(selected);
        pending.delete(selected);
        settle(call,parse(raw));
    }
    const globals=["searchTools","describeTool","describeNamespace"].map(name=>({name,spread:true}));
    if (journal?.version===2 ? journal.models : native(-2,"models",undefined))
        for (const name of ["getModelsOfType","getAvailableOfType","getModelOfType","classify","generateImages"])
            globals.push({name:"models."+name,spread:true});
    const AsyncFunction=Object.getPrototypeOf(async function(){}).constructor;
    vm=(0,eval)(PRELUDE_SOURCE)(bridge,stringify(tools),stringify(globals),storeJson);
    vm.run(new AsyncFunction("tools","console",'"use strict";\n'+code));
    return () => {
        if (!finished && pending.size) { advance(); return false; }
        if (!finished) vm.stalled();
        return reply;
    };
};

import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';
import {test} from 'node:test';

class Element {
    constructor(tag) {
        this.tagName=tag;
        this.className='';
        this.children=[];
        this.dataset={};
        this.attributes={};
        this.classList={add: value => this.className += ' '+value};
        const styles=new Map();
        this.style={setProperty:(k,v)=>styles.set(k,v),getPropertyValue:k=>styles.get(k)||''};
    }
    append(...children){this.children.push(...children);}
    setAttribute(key,value){this.attributes[key]=String(value);}
}
const context={
    URL, URLSearchParams, location:{search:''}, window:{},
    CSS:{supports:()=>true},
    document:{currentScript:{src:'http://127.0.0.1/streaming/overlay.js'},body:{dataset:{}},createElement:tag=>new Element(tag),createElementNS:(_,tag)=>new Element(tag)}
};
const script=fs.readFileSync(new URL('../../../resources/streaming/overlay.js',import.meta.url),'utf8');
vm.runInNewContext(script,context);
const {render,theme,kinds,newResults,extendsLine}=context.window.OmniStreaming;
function descendants(element, predicate){
    return [ ...(predicate(element)?[element]:[]),...element.children.flatMap(e=>descendants(e,predicate)) ];
}
const metrics=el=>descendants(el,n=>n.className.split(' ').includes('metric'));
const fixture={session:{wins:12,losses:5,winRate:70.6,mmrChange:20,startMmr:1450,streak:3},rank:{mmr:1470,tier:'Champion III',division:'Division II',tierIcon:18,playlist:'Doubles'},match:{active:true,blue:3,orange:2,clock:'1:30',goals:2,assists:1,saves:3,shots:4},graph:{points:[1450,1470],baseline:1450},history:[{win:true,playlist:'Doubles',score:'3-2'}],lobby:[{team:0,name:'You',self:true,mmr:1470,tierIcon:18,division:2}]};
test('all eight widgets render fixture data',()=>{
    assert.equal(kinds.length,8);
    for(const kind of kinds){
        const el=render(kind,fixture);
        assert.equal(el.dataset.widget,kind);
        assert.ok(el.children.length>1);
        assert.equal(descendants(el,n=>n.className==='empty').filter(n=>n.textContent!=='Waiting for players').length,0);
    }
    assert.equal(descendants(render('graph',fixture),n=>n.tagName==='polyline').length,1);
});
test('missing, selected and explicitly empty metric lists are different',()=>{
    for(const [kind,first,total] of [['session','wins',3],['mmr','change',3],['match','goals',4]]){
        assert.equal(metrics(render(kind,fixture)).length,total);
        assert.equal(metrics(render(kind,fixture,{fields:first})).length,1);
        const empty=render(kind,fixture,{fields:''});
        assert.equal(metrics(empty).length,0);
        assert.equal(descendants(empty,n=>n.textContent==='No metrics selected').length,1);
    }
});
test('a titleless live clock becomes explicitly final in overtime',()=>{
    const match={...fixture.match,clock:'+10:05'};
    const card=retained=>render('match',{match:{...match,retained}},{title:'0'});
    for(const retained of [false,true]){
        const widget=card(retained);
        assert.equal(descendants(widget,n=>n.tagName==='h2').length,0);
        assert.equal(descendants(widget,n=>n.className==='phase')[0].textContent,retained?'Final':'Live');
        assert.equal(descendants(widget,n=>n.textContent==='+10:05').length,1);
    }
    const idle=render('match',{match:{active:false}},{title:'0'});
    assert.equal(descendants(idle,n=>n.className==='phase').length,0);
});
test('roster division labels respect numeral format and exclude unranked and SSL',()=>{
    const lobby=[1,2,3,4].map(division=>({team:0,tierIcon:17,division}));
    lobby.push({team:1,tierIcon:0,division:1},{team:1,tierIcon:22,division:4},{team:1,tierIcon:18,division:0});
    for(const romanDivisions of [true,false]){
        const badges=descendants(render('lobby',{lobby,romanDivisions}),n=>n.className==='division-emblem');
        assert.deepEqual(badges.map(b=>b.alt), (romanDivisions?['I','II','III','IV']:['1','2','3','4']).map(n=>'Division '+n));
        assert.deepEqual(badges.map(b=>new URL(b.src).pathname), (romanDivisions?[0,1,2,3]:[4,5,6,7]).map(n=>'/images/Divisions/'+n+'.png'));
    }
});
test('roster shows signed streaks and leaves unknown streaks blank',()=>{
    const lobby=[3,-2,0,undefined].map(streak=>({team:0,streak}));
    const labels=descendants(render('lobby',{lobby}),n=>n.className.includes('roster-streak'));
    assert.deepEqual(labels.map(n=>[n.textContent,n.className]),[['W3','roster-streak win'],['L2','roster-streak loss']]);
});
test('anonymous render never inserts a supplied platform or name',()=>{
    const widget=render('lobby',{lobby:[{team:1,name:'FixturePlayer',platform:'EPIC'}]},{hideNames:'1'});
    assert.equal(descendants(widget,n=>n.className==='roster-name')[0].textContent,'Player 1');
    assert.equal(descendants(widget,n=>n.textContent==='EPIC'||n.textContent==='FixturePlayer').length,0);
});
test('hidden sources stop polling and discard a stale response on resume',async()=>{
    const timers=new Set(),requests=[];
    const body=new Element('body');
    body.dataset.live='1';
    body.replaceChildren=(...children)=>body.children=children;
    const document={...context.document,body,documentElement:new Element('html'),hidden:true,
        addEventListener(event,callback){this[event]=callback;}};
    vm.runInNewContext(script,{
        ...context,document,window:{},location:{href:'http://127.0.0.1/streaming/',search:'?widget=match'},
        AbortController,setTimeout,clearTimeout,
        setInterval:fn=>{timers.add(fn);return fn;},clearInterval:fn=>timers.delete(fn),
        fetch:(_,options)=>new Promise(resolve=>requests.push({signal:options.signal,resolve}))
    });
    const show=visible=>{document.hidden=!visible;document.visibilitychange();};
    const respond=async(index,blue)=>{
        requests[index].resolve({ok:true,text:async()=>JSON.stringify({match:{active:true,blue,orange:0}})});
        await new Promise(resolve=>setImmediate(resolve));
    };
    assert.equal(requests.length,0);
    show(true);
    assert.equal(requests.length,1);
    await respond(0,1);
    assert.equal(body.children.length,1);
    for(const tick of timers)tick();
    show(false);
    assert.equal(requests[1].signal.aborted,true);
    assert.equal(timers.size,0);
    assert.equal(body.children.length,0);
    show(true);
    await respond(2,3);
    await respond(1,2);
    assert.equal(descendants(body,n=>n.className==='blue')[0].textContent,'3');
});
test('only genuinely new results and points animate',()=>{
    const games=(...ids)=>ids.map(id=>({id}));
    assert.equal(newResults(games('b','a'),games('c','b','a')),1);
    assert.equal(newResults(games('b','a'),games('c','b')),1,'a full list drops its oldest game');
    assert.equal(newResults(games('b','a'),games('b','a')),0);
    assert.equal(newResults(games('b','a'),games('z','y')),0,'another account');
    assert.equal(newResults([],games('a')),0,'first load');
    assert.equal(newResults(games('a'),games('f','e','d','c','a')),0,'an import is not a new game');
    assert.equal(extendsLine([1,2],[1,2,3]),true);
    assert.equal(extendsLine([1,2,3],[2,3,4]),true);
    assert.equal(extendsLine([],[1,2]),true);
    assert.equal(extendsLine([1,2],[7,8,9]),false,'another playlist');
    assert.equal(extendsLine([1,2,3],[1,2]),false);
});
test('font override and alpha colours apply consistently',()=>{
    const el=new Element('html');
    theme(el,{card:'#11223380'},{opacity:'0',font:'mono'});
    assert.equal(el.style.getPropertyValue('--card-alpha'),'rgba(17,34,51,0)');
    assert.equal(el.style.getPropertyValue('--number-font'),'JetBrains');
    assert.equal(el.style.getPropertyValue('--display-font'),'JetBrains');
});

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
vm.runInNewContext(fs.readFileSync(new URL('../../../resources/streaming/overlay.js',import.meta.url),'utf8'),context);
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

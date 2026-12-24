import {marked} from '/marked.js'
import purify from '/purify.js'
const $ = id => document.getElementById(id)
const icon = node => {
  const i = node.tagName === 'I' ? node : document.createElement('i')
  i.style.setProperty('--icon','url(/icons/'+node.dataset.icon+'.svg)')
  if (node !== i) node.prepend(i)
}
document.querySelectorAll('[data-icon]').forEach(icon)
const labels = {queued:'排队中',reading:'读取中',processing:'解析中',finalizing:'整理中',
                cancelling:'取消中',succeeded:'已完成',failed:'失败',cancelled:'已取消'}
for (const [key,name] of Object.entries(labels)) $('filter').add(new Option(name,key))
const terminal = j => ['succeeded','failed','cancelled'].includes(j.status)
const route = id => '/api/v1/jobs/' + id
let current, doc, markdown, page = 0, zoom = 100, offset = null, total = 0
let fmt = 'render', boxFmt = 'render', selected, pinned, leave, loading, source = 'file', file
const names = JSON.parse(sessionStorage.names || '{}')
const title = j => names[j.id] || j.source_name || j.id
const renewals = new Map()
let timer
function toast(msg) {
  clearTimeout(timer)
  $('toast').textContent = msg
  $('toast').hidden = false
  timer = setTimeout(() => $('toast').hidden = true, 4200)
}
async function api(path,method='GET',body) {
  const res = await fetch(path,{method,body,headers:{'X-Inspector':'1',
    'Content-Type':typeof body==='string'?'application/json':'application/octet-stream'}})
  if (!res.ok) {
    const error = await res.json().catch(()=>({}))
    throw Error(res.status + ' · ' + (error.error || res.statusText))
  }
  if (res.status === 204) return
  return path.endsWith('format=markdown') ? res.text() : res.json()
}
function tabs(id, value, change) {
  const buttons = $(id).querySelectorAll('button')
  const paint = v => buttons.forEach(b => b.classList.toggle('on', b.value===v))
  paint(value)
  buttons.forEach(b => b.onclick = () => {paint(b.value);change(b.value)})
}
function display(node, text, format, data) {
  node.classList.toggle('raw',format !== 'render')
  if (format !== 'render') node.textContent = format==='json' ? JSON.stringify(data,null,2) : text
  else {
    // Only local job assets are permitted. Never insert model HTML directly.
    // Preserve TeX escapes and line breaks through Markdown parsing.
    const formulas = []
    const marker = 'OMNI' + crypto.randomUUID().replaceAll('-', '') + 'MATH'
    const source = text.replace(/\$\$[\s\S]+?\$\$|\\\[[\s\S]+?\\\]|\\\(.+?\\\)|\$[^$\n]+?\$/g, m => {
      formulas.push(m)
      return marker + formulas.length + 'END'
    })
    const html = marked.parse(source,{breaks:true})
    const fragment = purify.sanitize(html,{
      RETURN_DOM_FRAGMENT:true,
      ALLOWED_TAGS:'h1 h2 h3 h4 h5 h6 p br hr strong em del ul ol li blockquote pre code table thead tbody tfoot tr th td img span sup sub b i div'.split(' '),
      ALLOWED_ATTR:['src','alt','rowspan','colspan'],ALLOW_DATA_ATTR:false
    })
    for (const img of fragment.querySelectorAll('img')) {
      const asset = img.getAttribute('src') || ''
      if (!validAsset(asset)) img.remove()
      else {img.loading='lazy';img.src=route(current.id)+'/'+asset}
    }
    const placeholders = new RegExp(marker + '([0-9]+)END','g')
    const walker = document.createTreeWalker(fragment,NodeFilter.SHOW_TEXT)
    while (walker.nextNode()) {
      const part = walker.currentNode
      part.data = part.data.replace(placeholders, (s,n)=>formulas[n-1] || s)
    }
    node.replaceChildren(fragment)
    window.renderMathInElement?.(node,{throwOnError:false,trust:false,maxExpand:500,maxSize:25,
      delimiters:[{left:'$$',right:'$$',display:true},{left:'\\[',right:'\\]',display:true},
        {left:'\\(',right:'\\)',display:false},{left:'$',right:'$',display:false}]})
  }
  node.scrollTop = 0
}
const validAsset = path => /^assets\/[\w.-]+\.png$/.test(path || '')
function copy(text) {
  navigator.clipboard.writeText(text).then(()=>toast('已复制'),()=>toast('无法写入剪贴板'))
}
function blockText(b) {
  if (b.error) return b.error
  const s = b.text || ''
  if (['formula','equation'].includes(b.type) && s && !/^(\$\$|\\\[)/.test(s)) return '$$\n'+s+'\n$$'
  return (b.type==='title'?'# ':b.type==='heading'?'## ':'')+s
}
function result() {
  if (!doc) return
  const p = doc.pages[page], all = $('scope').value === 'all'
  const text = all ? markdown : p.blocks.filter(b=>b.reading_order!==null).map(b=>
    (validAsset(b.asset)?'![image]('+b.asset+')\n\n':'')+blockText(b)).join('\n\n')
  const data = all ? doc : p
  display($('result'),text,fmt,data)
  $('copy').onclick = () => copy(fmt==='json'?JSON.stringify(data,null,2):text)
  $('count').textContent = all ? doc.pages.length+' 页 · 全文' : p.blocks.length+' 个区块'
}
function closePop() {
  clearTimeout(leave)
  pinned = selected = null
  $('pop').hidden = true
  document.querySelector('.hot')?.classList.remove('hot')
  $('crop').removeAttribute('src')
}
function describe() {
  if (!selected) return
  const text = boxFmt==='raw' ? selected.raw_text || selected.text || selected.error : blockText(selected)
  display($('boxText'),text || '（无文本）',boxFmt,selected)
  $('copyBox').onclick = () => copy(boxFmt==='json'?JSON.stringify(selected,null,2):text || '')
}
function inspect(b,btn,lock) {
  if (pinned && !lock) return
  closePop()
  selected = b
  pinned = lock
  btn.classList.add('hot')
  const crop = b.extensions?.['omniocr.head']
  $('kind').textContent = b.type
  $('score').textContent = b.score==null ? '' : (b.score*100).toFixed(1)+'%'
  $('detail').textContent = [b.model, (crop?.bounds||b.bbox).map(Math.round).join(', '),
    crop && (crop.width+' × '+crop.height+' px'), b.rotation && b.rotation+'°',
    crop && !crop.asset && '裁剪图已超限'].filter(Boolean).join(' · ')
  const asset = crop?.asset || b.asset
  $('cropLink').hidden = !validAsset(asset)
  if (validAsset(asset)) $('cropLink').href = $('crop').src = route(current.id)+'/'+asset
  $('pin').setAttribute('aria-pressed',String(!!pinned))
  describe()
  const pop = $('pop'), rect = btn.getBoundingClientRect()
  pop.hidden = false
  const x = rect.right+10+pop.offsetWidth <= innerWidth ? rect.right+10 : rect.left-pop.offsetWidth-10
  pop.style.left = Math.max(8,x)+'px'
  pop.style.top = Math.max(8,Math.min(rect.top,innerHeight*.20-10))+'px'
}
const exitBox = () => { if (!pinned) leave = setTimeout(closePop,260) }
$('pop').onmouseenter = () => clearTimeout(leave)
$('pop').onmouseleave = exitBox
$('pin').onclick = () => $('pin').setAttribute('aria-pressed',String(pinned=!pinned))
$('close').onclick = closePop
document.addEventListener('keydown',e=>{if(e.key==='Escape')closePop()})
function draw() {
  closePop()
  const p = doc.pages[page]
  $('page').value = page+1
  $('page').max = $('pages').textContent = doc.pages.length
  $('prev').disabled = page===0
  $('next').disabled = page===doc.pages.length-1
  $('size').textContent = p.width+' × '+p.height+' px'
  $('missing').textContent = current.head?'该页预览不可用或超出限额':'普通任务未生成预览，请使用 Head 重新提交'
  $('sheet').hidden = true
  $('missing').hidden = !!current.head
  $('overlay').replaceChildren()
  $('canvas').scrollTo(0,0)
  $('boxes').disabled = current.pipeline!=='two_stage'
  if (current.head) {
    const img = new Image()
    img.id='preview'
    img.alt='第 '+p.page+' 页'
    $('preview').replaceWith(img)
    img.onload = () => {if (img.isConnected) $('sheet').hidden = false}
    img.onerror = () => {if (img.isConnected) $('missing').hidden = false}
    img.src = route(current.id)+'/assets/head-page-'+p.page+'.png'
    if (!$('boxes').disabled) for (const [index,b] of p.blocks.entries()) {
      const [x,y,r,t] = b.extensions?.['omniocr.head']?.bounds || b.bbox
      const btn = document.createElement('button')
      btn.className = 'box'
      const tint = /title|heading/.test(b.type)?'#9a4ad5':/table/.test(b.type)?'#048a77':
        /image|chart|figure/.test(b.type)?'#d67717':/formula/.test(b.type)?'#d74879':'#3566e6'
      btn.style.setProperty('--tint',tint)
      Object.assign(btn.style,{left:100*x/p.width+'%',top:100*y/p.height+'%',
        width:100*(r-x)/p.width+'%',height:100*(t-y)/p.height+'%'})
      const label=document.createElement('span')
      label.textContent=(index+1)+' '+b.type
      btn.append(label)
      btn.onmouseenter=()=>inspect(b,btn,false)
      btn.onmouseleave=exitBox
      btn.onclick=()=>inspect(b,btn,true)
      $('overlay').append(btn)
    }
  }
  result()
}
function setZoom(n) {
  closePop()
  zoom = Math.min(350,Math.max(50,n))
  $('sheet').style.width = $('zoom').textContent = zoom+'%'
}
$('minus').onclick=()=>setZoom(zoom-25)
$('plus').onclick=()=>setZoom(zoom+25)
$('zoom').onclick=()=>setZoom(100)
$('boxes').onclick=()=>{
  closePop()
  $('overlay').hidden=!$('overlay').hidden
  $('boxes').setAttribute('aria-pressed',String(!$('overlay').hidden))
}
$('prev').onclick=()=>{page--;draw()}
$('next').onclick=()=>{page++;draw()}
$('page').onchange=()=>{
  page=Math.max(0,Math.min(doc.pages.length-1,Math.floor(Number($('page').value))-1))
  draw()
}
$('scope').onchange=result
tabs('formats',fmt,v=>{fmt=v;result()})
tabs('boxFormats',boxFmt,v=>{boxFmt=v;describe()})
function clear() {
  closePop()
  current = doc = loading = markdown = null
  $('work').hidden = $('compare').hidden = true
  $('blank').hidden = false
  $('copy').onclick = $('copyBox').onclick = null
  $('boxText').replaceChildren()
  $('result').replaceChildren()
  $('overlay').replaceChildren()
  $('preview').removeAttribute('src')
}
async function show(job) {
  if (current?.id!==job.id) {
    clear()
    page=0
    setZoom(100)
    if (innerWidth<=900) $('sidebar').hidden=true
  }
  current=job
  $('blank').hidden=true
  $('work').hidden=false
  for (const btn of $('jobs').children) btn.classList.toggle('selected',btn.dataset.id===job.id)
  $('name').textContent=title(job)
  $('name').title=job.id
  $('state').dataset.state=job.status
  $('state').textContent=labels[job.status]
  $('mode').textContent=job.head ? (!job.pipeline?'调试':job.pipeline==='two_stage'?'两阶段':'单阶段')+' · Head'+
    (job.head_omitted?' · '+job.head_omitted+' 张预览超限':'') : 'Headless'
  $('download').hidden=job.source_type!=='upload'
  $('download').href=route(job.id)+'/source'
  $('download').download=title(job)
  $('cancel').hidden=terminal(job)
  $('remove').hidden=!terminal(job)
  if (doc || loading) return
  $('progress').hidden=false
  $('progress').textContent=job.error || labels[job.status]+' · 已处理 '+(job.pages_completed||0)+' 页'
  if (job.status!=='succeeded') return
  $('progress').textContent='读取解析结果…'
  const token=loading={}
  try {
    const url=route(job.id)+'/result'
    const [data,md]=await Promise.all([api(url),api(url+'?format=markdown')])
    if (token!==loading) return
    if (!data.pages?.length) throw Error('结果中没有页面')
    doc=data
    markdown=md
    $('progress').hidden=true
    $('compare').hidden=false
    draw()
  } catch(e) {
    if (token===loading) $('progress').textContent=e.message
  } finally { if (token===loading) loading=null }
}
let revision=0
async function refresh(auto=false) {
  const rev=++revision, filter=$('filter').value
  const list=start=>api('/api/v1/jobs?limit=30&offset='+start+'&status='+filter)
  try {
    const follow=offset===null
    let data=await list(offset??0)
    const start=follow ? Math.max(0,data.total-30) : Math.min(offset,Math.max(data.total-1,0))
    if (start!==data.offset) data=await list(start)
    if (rev!==revision) return
    $('connection').classList.add('online')
    $('hint').textContent='拖入文件，或从左侧选择已有任务'
    total=data.total
    $('total').textContent=total
    $('range').textContent=total?(start+1)+'–'+(start+data.items.length)+' / '+total:'暂无任务'
    $('older').disabled=start===0
    $('newer').disabled=start+data.items.length>=total
    $('older').onclick=()=>{offset=Math.max(0,start-30);refresh()}
    $('newer').onclick=()=>{offset=start+60>=total?null:start+30;refresh()}
    const rows=data.items.reverse().map(job=>{
      const btn=document.createElement('button')
      btn.dataset.id=job.id
      btn.className='job'+(job.id===current?.id?' selected':'')
      btn.title=job.id
      btn.dataset.icon=job.head?'scan-text':'file-text'
      icon(btn)
      const name=document.createElement('strong')
      name.textContent=title(job)
      const meta=document.createElement('span'), status=document.createElement('em')
      status.dataset.state=job.status
      status.textContent=labels[job.status]
      meta.append(status,' · '+job.pages_completed+' 页 · '+job.id.slice(0,6))
      btn.append(name,meta)
      btn.onclick=()=>show(job)
      return btn
    })
    $('jobs').replaceChildren(...rows)
    if (!rows.length) $('jobs').textContent='暂无匹配任务'
    const found=data.items.find(j=>j.id===current?.id)
    if (found && (!terminal(current)||!auto)) show(found)
    if (!current && rows.length && !auto) show(data.items[0])
  } catch(e) {
    $('connection').classList.remove('online')
    $('hint').textContent=e.message
    if (!auto) toast(e.message)
  }
}
function track(job) {
  const id=job.id, lease=job.job_lease
  const wait=Math.min(1500,(lease?.timeout_seconds||60)*300)
  const tick=async()=>{
    try {
      let next
      if (lease && !lease.renew_on_poll) {
        try {next=await api(route(id)+'/renew','POST','')}
        catch(e) {if (!e.message.startsWith('409')) throw e}
      }
      next ||= await api(route(id))
      if (current?.id===id) show(next)
      if (terminal(next)) {renewals.delete(id);refresh(true);return}
    } catch(e) {
      if (e.message.startsWith('404')) {renewals.delete(id);return}
      toast(e.message)
    }
    renewals.set(id,setTimeout(tick,wait))
  }
  renewals.set(id,setTimeout(tick,wait))
}
$('refresh').onclick=()=>refresh()
$('filter').onchange=()=>{offset=null;clear();refresh()}
$('collapse').onclick=()=>$('sidebar').hidden=!$('sidebar').hidden
async function action(remove) {
  const id=current.id
  if (!confirm(remove?'删除任务及其所有输出？':'取消这个任务？')) return
  try {
    const state=await api(route(id)+(remove?'':'/cancel'),remove?'DELETE':'POST',remove?undefined:'')
    if (id===current?.id) remove?clear():show(state)
    if (remove) {delete names[id];sessionStorage.names=JSON.stringify(names)}
    refresh()
  } catch(e) {toast(e.message)}
}
$('cancel').onclick=()=>action(false)
$('remove').onclick=()=>action(true)
tabs('inputModes',source,v=>{
  source=v
  $('drop').hidden=v!=='file'
  $('path').hidden=v!=='path'
})
function pick(f) {
  file=f
  $('filename').textContent=f?.name||'点击选择或拖入文件'

}
$('new').onclick=()=>{pick();$('file').value='';$('dialog').showModal()}
$('choose').onclick=()=>{$('new').click();$('inputModes').firstChild.click();$('file').click()}
$('dismiss').onclick=()=>$('dialog').close()
$('file').onchange=()=>pick($('file').files[0])
document.ondragover=e=>e.preventDefault()
document.ondrop=e=>{
  e.preventDefault()
  if ($('send').disabled) return
  if (!$('dialog').open) $('dialog').showModal()
  $('inputModes').firstChild.click()
  pick(e.dataTransfer.files[0])
}
$('create').onsubmit=async e=>{
  e.preventDefault()
  const local=source==='file', path=$('path').value.trim()
  if (local?!file:!path) return alert(local?'请选择文件':'请输入服务端路径')
  const name=local?file.name:path.split('/').pop()
  const params=new URLSearchParams()
  if ($('head').checked) params.set('head','1')
  if (local) params.set('extension',name.match(/\.[^.]+$/)?.[0]||'')
  $('send').disabled=true
  try {
    const job=await api('/api/v1/jobs'+(local?'/upload':'')+'?'+params,'POST',local?file:JSON.stringify({path}))
    track(job)
    names[job.id]=name
    sessionStorage.names=JSON.stringify(names)
    $('dialog').close()
    $('filter').value=''
    offset=null
    show({...job,source_type:local?'upload':'path',head:$('head').checked})
    refresh()
  } catch(err) {alert(err.message)}
  finally {$('send').disabled=false}
}
$('address').textContent=await api('/service')
await refresh()
setInterval(()=>refresh(true),4000)

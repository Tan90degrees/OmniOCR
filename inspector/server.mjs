import http from 'node:http'
import https from 'node:https'
import {readFile} from 'node:fs/promises'
import {extname} from 'node:path'

const target = new URL(process.argv[2] || 'http://127.0.0.1:8080')
if (!['http:', 'https:'].includes(target.protocol) || target.username || target.password ||
    target.search || target.hash) throw Error('请提供 http(s) 服务地址，鉴权请用 OMNIOCR_TOKEN')
const port = Number(process.env.INSPECTOR_PORT || 5173)
const local = '127.0.0.1:' + port
const assets = new Map([
  ['/', 'index.html'], ['/app.js','app.js'], ['/style.css','style.css'],
  ['/marked.js','node_modules/marked/lib/marked.esm.js'],
  ['/purify.js','node_modules/dompurify/dist/purify.es.mjs'],
  ['/math.js','node_modules/katex/dist/contrib/auto-render.min.js'],
  ['/katex.js','node_modules/katex/dist/katex.min.js'],
  ['/katex.css','node_modules/katex/dist/katex.min.css']
])
const types = {'.html':'text/html; charset=utf-8','.js':'text/javascript','.css':'text/css',
               '.svg':'image/svg+xml','.woff2':'font/woff2','.woff':'font/woff','.ttf':'font/ttf'}
http.createServer(async (req, res) => {
  function fail(code, error) {
    if (res.headersSent) return res.destroy()
    res.writeHead(code, {'content-type':'application/json'})
    res.end(JSON.stringify({error}))
  }
  if (req.headers.host !== local || (req.headers.origin && req.headers.origin !== 'http://' + local) ||
      ['cross-site','same-site'].includes(req.headers['sec-fetch-site'])) return fail(403,'仅允许本地工作台')
  res.setHeader('X-Content-Type-Options','nosniff')
  res.setHeader('Content-Security-Policy',"default-src 'self'; style-src 'self' 'unsafe-inline'; object-src 'none'; frame-ancestors 'none'; base-uri 'none'; form-action 'none'")
  const path = req.url.split('?')[0]
  if (path === '/service') return res.end(JSON.stringify(target.href))
  if (path.startsWith('/api/')) {
    if (!/^\/api\/v1\/jobs(?:\/upload|\/[a-f0-9]+(?:\/(?:source|renew|cancel|result|assets\/[\w.-]+\.png))?)?$/i.test(path) ||
        !['GET','POST','DELETE'].includes(req.method) ||
        (req.method !== 'GET' && req.headers['x-inspector'] !== '1')) return fail(403,'不支持的操作')
    const headers = {}
    for (const key of ['content-type','content-length']) if (req.headers[key]) headers[key] = req.headers[key]
    if (process.env.OMNIOCR_TOKEN) headers.authorization = 'Bearer ' + process.env.OMNIOCR_TOKEN
    const remote = target.protocol === 'https:' ? https : http
    const upstream = remote.request(target, {
      method:req.method, path:target.pathname.replace(/\/$/,'') + req.url.slice(4), headers
    }, incoming => {
      const type = incoming.headers['content-type'] || 'application/octet-stream'
      res.writeHead(incoming.statusCode, {'cache-control':'no-store',
        'content-type': /^(image\/png|application\/json|application\/octet-stream|text\/plain|text\/markdown)\b/i.test(type) ? type : 'text/plain'})
      incoming.on('error', () => res.destroy())
      incoming.pipe(res)
    })
    upstream.on('error', err => fail(502,'无法访问 OmniOCR：' + err.message))
    upstream.setTimeout(120000, () => upstream.destroy(Error('请求超时')))
    res.on('close', () => upstream.destroy())
    req.pipe(upstream)
    return
  }
  let file = assets.get(path)
  if (/^\/fonts\/KaTeX_[\w-]+\.(woff2?|ttf)$/.test(path)) file = 'node_modules/katex/dist' + path
  if (/^\/icons\/[a-z0-9-]+\.svg$/.test(path)) file = 'node_modules/lucide-static' + path
  if (!file) return fail(404,'未找到')
  try {
    const data = await readFile(new URL(file,import.meta.url))
    res.writeHead(200,{'content-type':types[extname(path)] || types['.html']})
    res.end(data)
  } catch { fail(404,'资源缺失，请先执行 npm ci') }
}).listen(port,'127.0.0.1', () => console.log('OmniOCR Inspector  http://' + local + '  →  ' + target.href))

//! The admin page's HTML, style and script. Every value it shows arrives as JSON and is written with textContent or
//! setAttribute; the page's policy forbids building HTML from text.

#include "quackapi_admin.hpp"

namespace duckdb {

const char *const QUACKAPI_ADMIN_STYLE = R"CSS(
:root { color-scheme: light dark;
  --ground: light-dark(#ffffff, #14171c); --soft: light-dark(#f2f4f7, #1d2229); --rule: light-dark(#dde1e7, #313842);
  --ink: light-dark(#14181f, #e9ecf0); --quiet: light-dark(#5a6472, #a0a9b5);
  --busy: light-dark(#2a78d6, #3987e5); --other: light-dark(#8b95a3, #77818e);
  --error: light-dark(#c62f30, #f07071); --band: light-dark(#0f3a73, #0c2c57) }
* { box-sizing: border-box; min-width: 0 }
body { margin: 0; background: var(--ground); color: var(--ink); font: 16px/1.5 system-ui, sans-serif }
h1, h2, p, dl, dd { margin: 0 }
h1 { font-size: 1rem; font-weight: 600 }
h2 { font-size: 1.25rem; line-height: 1.2; font-weight: 600; letter-spacing: -.01em }
[hidden] { display: none !important }
.wide { max-width: 1180px; margin: 0 auto; padding: 0 16px }
.quiet { color: var(--quiet) }
.error { color: var(--error); font-weight: 500 }
.top { background: var(--band); color: #fff }
.top .wide { display: flex; gap: 8px 16px; align-items: center; min-height: 52px; flex-wrap: wrap }
.top h1 { margin-right: auto }
.top p { font-size: .875rem; opacity: .85; font-variant-numeric: tabular-nums }
button, input { font: inherit; color: inherit }
button { min-height: 36px; padding: 0 14px; border: 1px solid var(--rule); border-radius: 6px; background: var(--ground);
  cursor: pointer; white-space: nowrap }
button:hover { background: var(--soft) }
button:disabled { cursor: default; color: var(--quiet); background: none }
.top button { background: none; border-color: #ffffff66 }
.top button:hover { background: #ffffff22 }
:focus-visible { outline: 2px solid var(--busy); outline-offset: 2px }
.top :focus-visible { outline-color: #fff }
#signin { max-width: 26rem; padding-top: 12vh }
#signin label { display: block; margin: 24px 0 6px; font-weight: 500 }
#signin input { width: 100%; height: 44px; padding: 0 12px; border: 1px solid var(--other); border-radius: 6px;
  background: var(--ground) }
#signin button { margin-top: 12px; height: 44px; background: var(--band); border-color: var(--band); color: #fff }
#signin .error { min-height: 1.5em; margin-top: 12px }
#notice { background: light-dark(#fdeeee, #3a1f21); padding: 10px 0 }
section { padding: 36px 0 0 }
.head { display: flex; gap: 8px 16px; align-items: center; flex-wrap: wrap; margin-bottom: 10px }
.head h2 { margin-right: auto }
.choice { display: flex; flex-wrap: wrap; gap: 4px }
.choice button { border-color: transparent; background: none; padding: 0 10px; color: var(--quiet); font-size: .875rem }
.choice button[aria-pressed=true] { background: var(--soft); color: var(--ink); font-weight: 500 }
.server + .server { margin-top: 28px }
.server h2 { overflow-wrap: anywhere }
.pool { display: grid; grid-template-columns: repeat(auto-fill, minmax(26px, 1fr)); gap: 4px; margin: 14px 0 12px }
.pool i { height: 30px; border-radius: 3px }
.pool i, .key i { box-shadow: inset 0 0 0 1px var(--other) }
.pool i.busy, .key i.busy { background: var(--other) }
.pool i.query, .key i.query { background: var(--busy); box-shadow: none }
.key { display: flex; flex-wrap: wrap; gap: 4px 18px; font-size: .875rem; color: var(--quiet) }
.key i { display: inline-block; width: 12px; height: 12px; margin-right: 6px; vertical-align: -1px }
.facts { display: flex; flex-wrap: wrap; gap: 4px 24px; font-size: .875rem; margin-top: 10px }
.facts div { display: flex; gap: 6px }
.facts dt { color: var(--quiet) }
.facts dd, td { font-variant-numeric: tabular-nums }
.graphs { display: grid; grid-template-columns: repeat(auto-fit, minmax(280px, 1fr)); gap: 24px 32px }
.graph h2 { font-size: 1rem; letter-spacing: 0 }
.graph h2 span { font-weight: 400; color: var(--quiet); font-size: .875rem }
.graph svg { display: block; width: 100%; height: 96px; margin-top: 8px; overflow: visible; touch-action: pan-y }
.graph .line { fill: none; stroke: var(--busy); stroke-width: 2; vector-effect: non-scaling-stroke;
  stroke-linejoin: round }
.graph .axis { stroke: var(--rule); vector-effect: non-scaling-stroke }
.graph .mark { stroke: var(--quiet); vector-effect: non-scaling-stroke }
.ends { display: flex; justify-content: space-between; font-size: .8rem; color: var(--quiet); margin-top: 4px }
#longer { margin-top: 12px }
.scroll { overflow-x: auto }
table { border-collapse: collapse; width: 100%; font-size: .875rem }
th { font-weight: 500; color: var(--quiet); text-align: right; white-space: nowrap }
td { text-align: right; white-space: nowrap }
th, td { padding: 7px 0 7px 16px }
tbody { border-top: 1px solid var(--rule) }
th:first-child, td:first-child { padding-left: 0 }
.text { text-align: left }
td.path { white-space: normal; overflow-wrap: anywhere; min-width: 11rem }
td button { min-height: 30px; padding: 0 10px }
button.open { all: unset; cursor: pointer; overflow-wrap: anywhere; text-decoration: underline;
  text-decoration-color: var(--rule); text-underline-offset: 3px }
button.open:hover { text-decoration-color: currentColor }
button.open:focus-visible { outline: 2px solid var(--busy); outline-offset: 2px }
td.more { padding: 0 0 12px; text-align: left; white-space: normal }
td.more dl { display: grid; grid-template-columns: max-content 1fr; gap: 2px 16px }
td.more dt { color: var(--quiet) }
td.more dd { overflow-wrap: anywhere }
pre { margin: 0; font: .8rem/1.5 ui-monospace, monospace; white-space: pre-wrap; overflow-wrap: anywhere }
.stages { display: grid; grid-template-columns: max-content minmax(16px, 240px) max-content; gap: 0 8px; align-items: center }
.stages i { display: block; height: 8px; min-width: 1px; border-radius: 0 4px 4px 0; background: var(--busy) }
.spent { text-align: right; font-variant-numeric: tabular-nums }
.empty { padding: 10px 0; border-top: 1px solid var(--rule); font-size: .875rem; color: var(--quiet) }
main { padding-bottom: 64px }
@media (max-width: 720px) {
  .less { display: none }
  .less:first-child + * { padding-left: 0 }
  .top .wide { padding-top: 8px; padding-bottom: 8px }
  .top p { order: 1; width: 100% }
  th, td { padding-left: 12px }
  td.path { min-width: 8rem }
  button, .choice button { min-height: 44px }
  td button { min-height: 40px }
  .pool { grid-template-columns: repeat(auto-fill, minmax(20px, 1fr)) }
}
)CSS";

const char *const QUACKAPI_ADMIN_BODY = R"HTML(
<header class="top"><div class="wide">
  <h1>Quackapi admin</h1>
  <p id="updated" hidden></p>
  <button id="pause" type="button" hidden>Pause</button>
  <button id="leave" type="button" hidden>Sign out</button>
</div></header>
<form id="signin" class="wide" hidden>
  <h2>Sign in to see this server</h2>
  <label for="credential">API key or token</label>
  <input id="credential" type="password" autocomplete="current-password" required>
  <button>Sign in</button>
  <p id="refused" class="error" role="alert"></p>
</form>
<div id="notice" role="alert" hidden><p class="wide"></p></div>
<main id="page" class="wide" hidden>
  <section id="servers" aria-label="Servers"></section>
  <section class="graphs" aria-label="Since this page opened">
    <div class="graph" id="rate"></div>
    <div class="graph" id="load"></div>
  </section>
  <section>
    <div class="head"><h2>Running now</h2></div>
    <div id="running"></div>
  </section>
  <section>
    <div class="head"><h2>Routes in the last minute</h2>
      <div class="choice" id="order" role="group" aria-label="Sort routes by">
        <button type="button" value="busy">Busiest</button>
        <button type="button" value="slow">Slowest</button>
        <button type="button" value="errors">Most errors</button>
        <button type="button" value="path">Path</button>
      </div></div>
    <div id="routes"></div>
  </section>
  <section id="queues-section" hidden>
    <div class="head"><h2>Queues</h2></div>
    <div id="queues"></div>
  </section>
  <section>
    <div class="head"><h2>Finished requests</h2>
      <div class="choice" id="filter" role="group" aria-label="Show requests">
        <button type="button" value="all">All</button>
        <button type="button" value="errors">Errors only</button>
        <button type="button" value="slow">Slowest first</button>
      </div></div>
    <div id="requests"></div>
    <button id="longer" type="button">Show 100</button>
  </section>
</main>
)HTML";

const char *const QUACKAPI_ADMIN_SCRIPT = R"JS(
'use strict'
const EVERY_MS = 2000, HISTORY = 150
const at = id => document.getElementById(id)
const base = location.pathname.replace(/\/+$/, '')
// The credential stays in this variable: a reload asks again, and no other page of this address can read it.
let credential = '', data = null, paused = false, timer = 0, lastAnswer = 0
let order = 'busy', filter = 'all', length = 20
// Finished requests the page keeps, and the number of the last one it has seen.
let finished = [], seen = 0
const history = [], cancels = new Map()

const make = (tag, props, ...children) => {
  const node = document.createElement(tag)
  for (const [name, value] of Object.entries(props || {})) {
    if (name.startsWith('on')) node.addEventListener(name.slice(2), value)
    else if (value !== null && value !== undefined && value !== false) node.setAttribute(name, value === true ? '' : value)
  }
  node.append(...children.filter(child => child !== null && child !== undefined))
  return node
}
const put = (node, text) => { if (node.textContent !== text) node.textContent = text }
const number = value => value === null || value === undefined ? '' : Number(value).toLocaleString('en-US')
const rate = value => value === 0 ? '0' : value < 0.1 ? '<0.1' : value < 10 ? value.toFixed(1) : number(Math.round(value))
const time = ms => ms === null || ms === undefined ? '' : ms < 0.1 ? '<0.1 ms' : ms < 10 ? ms.toFixed(1) + ' ms' : ms < 1000 ? Math.round(ms) + ' ms'
  : ms < 60000 ? (ms / 1000).toFixed(1) + ' s' : Math.floor(ms / 60000) + ' min ' + Math.floor(ms / 1000 % 60) + ' s'
const size = bytes => bytes < 1024 ? bytes + ' B' : bytes < 1048576 ? Math.round(bytes / 1024) + ' kB' : (bytes / 1048576).toFixed(1) + ' MB'
const list = value => value || []
const several = () => list(data.servers).length > 1

const call = (path, options) => fetch(base + path, {
  cache: 'no-store', credentials: 'same-origin', signal: AbortSignal.timeout(10000), ...options,
  headers: { ...(credential ? { Authorization: 'Bearer ' + credential } : {}), ...(options && options.headers) } })

// A table whose rows keep their identity between refreshes, so that focus, open rows and scrolling survive.
const table = (box, columns, empty) => {
  const rows = new Map(), open = new Set()
  const head = make('thead', null, make('tr', null, ...columns.map(column =>
    make('th', { class: column.class || null, scope: 'col' }, column.title))))
  const element = make('table', null, head)
  const none = make('p', { class: 'empty' }, empty)
  box.append(make('div', { class: 'scroll' }, element), none)
  return (items, keyOf, detailsOf, emptyText) => {
    put(none, emptyText || empty)
    none.hidden = items.length > 0
    element.hidden = items.length === 0
    const seen = new Set()
    let previous = head
    for (const item of items) {
      const key = keyOf(item)
      if (seen.has(key)) continue
      seen.add(key)
      let row = rows.get(key)
      if (!row) {
        row = { cells: columns.map(column => make('td', { class: column.class || null })) }
        const more = make('td', { class: 'more', colspan: columns.length })
        row.more = make('tr', { hidden: true }, more)
        row.body = make('tbody', null, make('tr', null, ...row.cells), row.more)
        row.toggle = make('button', { type: 'button', class: 'open', 'aria-expanded': 'false', onclick: () => {
          open.has(key) ? open.delete(key) : open.add(key)
          row.show()
        } })
        rows.set(key, row)
      }
      row.show = () => {
        const shown = open.has(key)
        row.more.hidden = !shown
        row.toggle.setAttribute('aria-expanded', String(shown))
        if (!shown) return
        const parts = detailsOf(item).filter(([, value]) => value !== null && value !== undefined && value !== '')
        const text = JSON.stringify(parts)
        if (row.text === text) return
        row.text = text
        row.more.firstChild.replaceChildren(make('dl', null, ...parts.flatMap(([name, value]) => [
          make('dt', null, name), make('dd', null, name === 'SQL' ? make('pre', null, value) : name === 'Time' ? timeline(value) : String(value))])))
      }
      columns.forEach((column, i) => column.draw(row.cells[i], item, row))
      row.show()
      if (previous.nextSibling !== row.body) previous.after(row.body)
      previous = row.body
    }
    for (const [key, row] of rows) if (!seen.has(key)) { row.body.remove(); rows.delete(key); open.delete(key) }
  }
}
// The stages of a request in the order they ran, each as long as its share of the whole.
const STAGES = ['Finding the route', 'Sign-in and limits', 'Connection, middleware', 'Reading values', 'Preparing the SQL',
  'Checking values', 'Running the SQL', 'Writing the answer', 'Finishing']
const timeline = stages => {
  const longest = Math.max(...stages, 0.001)
  return make('div', { class: 'stages' }, ...stages.flatMap((ms, i) => {
    if (ms === null) return []
    const bar = make('i')
    bar.style.width = ms / longest * 100 + '%'
    return [make('span', null, STAGES[i]), make('span', null, bar), make('span', { class: 'spent' }, time(ms))]
  }))
}
// Keeps the 100 latest, 100 latest errors and 100 slowest requests.
const collect = () => {
  // This page's own last request is always newer than what it has seen, so nothing at all means a new process.
  if (seen && data.seq === null) { seen = 0; finished = []; return }
  const all = [...new Map([...finished, ...list(data.requests)].map(item => [item.seq, item])).values()]
    .sort((a, b) => b.seq - a.seq)
  const keep = new Set([...all.slice(0, 100), ...all.filter(item => item.status >= 400).slice(0, 100),
    ...[...all].sort((a, b) => b.duration_ms - a.duration_ms).slice(0, 100)])
  finished = all.filter(item => keep.has(item))
  seen = data.seq || 0
}
const cell = (title, value, kind) => ({ title, class: kind, draw: (node, item) => put(node, value(item)) })
const pathCell = (title, value) => ({ title, class: 'text path', draw: (node, item, row) => {
  put(row.toggle, value(item))
  if (!node.firstChild) node.append(row.toggle)
} })
const errorCell = (title, value, bad, kind) => ({ title, class: kind, draw: (node, item) => {
  put(node, value(item))
  node.classList.toggle('error', bad(item))
} })

)JS"
                                          R"JS(const cancel = async id => {
  cancels.set(id, 'Cancelling')
  draw()
  try {
    const answer = await call('/cancel', { method: 'POST', headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ request_id: id }) })
    const body = await answer.json()
    cancels.set(id, answer.ok ? body.cancelled ? 'Cancelled' : 'Not running SQL' : '')
    if (!answer.ok) notice('The request was not cancelled: ' + body.detail)
  } catch (error) {
    cancels.set(id, '')
    notice('The request was not cancelled, because the server did not answer.')
  }
  draw()
}
const cancelCell = { title: '', draw: (node, item) => {
  if (!node.firstChild) node.append(make('button', { type: 'button', onclick: event => {
    const button = event.currentTarget
    if (button.dataset.sure) { delete button.dataset.sure; return cancel(button.dataset.id) }
    button.dataset.sure = 'yes'
    button.textContent = 'Cancel this?'
    setTimeout(() => { if (button.dataset.sure) { delete button.dataset.sure; draw() } }, 4000)
  } }))
  const button = node.firstChild, state = item.cancelled ? 'Cancelled' : cancels.get(item.request_id)
  button.dataset.id = item.request_id || ''
  button.disabled = !item.request_id || state === 'Cancelling' || state === 'Cancelled'
  button.setAttribute('aria-label', 'Cancel ' + item.method + ' ' + item.path)
  if (!button.dataset.sure) put(button, state || 'Cancel')
} }

const method = item => item.method || ''
const drawRunning = table(at('running'), [
  pathCell('Request', item => (method(item) + ' ' + (item.path || 'Still arriving')).trim()),
  cell('Doing', item => item.stage, 'text'),
  cell('For', item => time(item.age_ms)),
  cell('Client', item => item.client_ip || '', 'text less'),
  cancelCell], 'No request is running.')
const drawRoutes = table(at('routes'), [
  pathCell('Route', item => (method(item) + ' ' + (item.path || 'No route matched')).trim()),
  cell('Requests/s', item => rate(item.requests_per_sec)),
  errorCell('Errors', item => number(item.client_errors + item.server_errors), item => item.server_errors > 0),
  cell('Typical', item => time(item.p50_ms), 'less'),
  cell('Slowest 1%', item => time(item.p99_ms)),
  cell('Slowest', item => time(item.max_ms), 'less')], 'No route exists yet. Add one with CREATE ROUTE.')
const drawRequests = table(at('requests'), [
  cell('Time', item => new Date(item.received_at).toLocaleTimeString(), 'text less'),
  pathCell('Request', item => method(item) + ' ' + item.path),
  errorCell('Status', item => String(item.status), item => item.status >= 500),
  cell('Took', item => time(item.duration_ms)),
  cell('Size', item => size(item.bytes_out || 0), 'less')], 'No request has finished yet.')
const drawQueues = table(at('queues'), [
  cell('Queue', item => item.name, 'text'),
  cell('Waiting', item => number(item.depth)),
  cell('In progress', item => number(item.in_flight)),
  errorCell('Failed for good', item => number(item.dead), item => item.dead > 0)], 'No queue exists.')

const serverBlocks = new Map()
const drawServers = () => {
  const box = at('servers'), ports = new Set()
  for (const server of list(data.servers)) {
    ports.add(server.port)
    let block = serverBlocks.get(server.port)
    if (!block) {
      block = { title: make('h2'), pool: make('div', { class: 'pool', role: 'img' }), facts: make('dl', { class: 'facts' }) }
      block.root = make('div', { class: 'server' }, block.title, block.pool, make('div', { class: 'key' },
        ...[['query', 'Running SQL'], ['busy', 'Other work'], [null, 'Free']].map(([kind, name]) =>
          make('span', null, make('i', { class: kind }), name))), block.facts)
      serverBlocks.set(server.port, block)
      box.append(block.root)
    }
    put(block.title, server.busy + ' of ' + server.workers + ' workers busy' + (several() ? ' on port ' + server.port : ''))
    const running = list(data.running).filter(request => request.port === server.port && request.stage !== 'streaming')
    const cells = Math.min(Math.max(server.workers, server.busy), 256)
    while (block.pool.childElementCount < cells) block.pool.append(make('i'))
    while (block.pool.childElementCount > cells) block.pool.lastChild.remove()
    // The worker answering this page is counted as busy but is not among the running requests.
    ;[...block.pool.children].forEach((worker, i) => {
      const request = running[i]
      worker.className = i >= server.busy ? '' : !request ? 'busy' : request.stage === 'query' ? 'busy query' : 'busy'
      worker.title = request ? method(request) + ' ' + request.path + ', ' + time(request.age_ms) : ''
    })
    block.pool.setAttribute('aria-label', server.busy + ' of ' + server.workers + ' workers busy')
    const facts = [['Address', server.url], ['Waiting for a worker', server.waiting], ['Open connections', server.connections],
      ['Open streams', server.streams], ['Turned away', server.rejected]].filter(([, value]) => value !== null)
    block.facts.replaceChildren(...facts.map(([name, value]) => make('div', null, make('dt', null, name),
      make('dd', name === 'Waiting for a worker' && value > 0 || name === 'Turned away' && value > 0 ? { class: 'error' } : null,
        typeof value === 'number' ? number(value) : value))))
  }
  for (const [port, block] of serverBlocks) if (!ports.has(port)) { block.root.remove(); serverBlocks.delete(port) }
}

const SVG = 'http://www.w3.org/2000/svg'
const graph = (box, title, valueOf, textOf) => {
  const svg = document.createElementNS(SVG, 'svg'), now = make('span')
  const shape = (tag, name, attributes) => {
    const node = document.createElementNS(SVG, tag)
    node.setAttribute('class', name)
    for (const [key, value] of Object.entries(attributes || {})) node.setAttribute(key, value)
    svg.append(node)
    return node
  }
  svg.setAttribute('viewBox', '0 0 100 100')
  svg.setAttribute('preserveAspectRatio', 'none')
  svg.setAttribute('role', 'img')
  shape('line', 'axis', { x1: 0, x2: 100, y1: 100, y2: 100 })
  const line = shape('path', 'line'), mark = shape('line', 'mark', { y1: 0, y2: 100, visibility: 'hidden' })
  box.append(make('h2', null, title + ' ', now), svg,
    make('p', { class: 'ends' }, make('span', null, HISTORY * EVERY_MS / 60000 + ' minutes ago'), make('span', null, 'Now')))
  let pointed = null
  const x = i => 100 - (history.length - 1 - i) * 100 / (HISTORY - 1)
  const paint = () => {
    const top = Math.max(1, ...history.map(valueOf)), last = history[history.length - 1]
    line.setAttribute('d', history.map((point, i) => (i ? 'L' : 'M') + x(i).toFixed(2) + ' ' + (100 - valueOf(point) / top * 96).toFixed(2)).join(''))
    const point = pointed === null ? last : history[pointed]
    mark.setAttribute('visibility', pointed === null ? 'hidden' : 'visible')
    if (pointed !== null) { mark.setAttribute('x1', x(pointed)); mark.setAttribute('x2', x(pointed)) }
    const text = !point ? '' : textOf(point) + (pointed === null ? ' now, highest ' + textOf(history.reduce((best, other) =>
      valueOf(other) > valueOf(best) ? other : best)) : ' at ' + new Date(point.at).toLocaleTimeString())
    put(now, text)
    svg.setAttribute('aria-label', title + ': ' + text)
  }
  svg.addEventListener('pointermove', event => {
    const area = svg.getBoundingClientRect(), wanted = (event.clientX - area.left) / area.width * 100
    if (!history.length) return
    pointed = Math.max(0, Math.min(history.length - 1, Math.round(history.length - 1 - (100 - wanted) * (HISTORY - 1) / 100)))
    paint()
  })
  svg.addEventListener('pointerleave', () => { pointed = null; paint() })
  return paint
}
const drawRate = graph(at('rate'), 'Requests per second', point => point.rate, point => rate(point.rate))
const drawLoad = graph(at('load'), 'Busy workers', point => point.busy, point => number(point.busy))

let previous = null
const remember = () => {
  const total = list(data.routes).reduce((sum, route) => sum + route.requests_total, 0)
  const busy = list(data.servers).reduce((sum, server) => sum + server.busy, 0)
  // Totals shrink when a server stops; that is not a negative rate.
  if (previous && data.now > previous.at) {
    history.push({ at: data.now, rate: Math.max(0, total - previous.total) * 1000 / (data.now - previous.at), busy })
    if (history.length > HISTORY) history.shift()
  }
  previous = { at: data.now, total }
}

const orders = {
  busy: (a, b) => b.requests - a.requests, slow: (a, b) => (b.p99_ms || 0) - (a.p99_ms || 0),
  errors: (a, b) => b.server_errors - a.server_errors || b.client_errors - a.client_errors, path: () => 0 }
const draw = () => {
  if (!data) return
  drawServers()
  drawRate()
  drawLoad()
  drawRunning(list(data.running), item => item.port + ' ' + (item.request_id || item.client_ip + item.path), item => [
    ['SQL', item.sql], ['Route', item.route_name], ['In this step for', time(item.stage_ms)], ['Client', item.client_ip],
    ['Request ID', item.request_id], ['Port', several() ? item.port : null]])
  drawRoutes([...list(data.routes)].sort(orders[order]), item => item.port + ' ' + item.name, item => [
    ['SQL', item.sql], ['Name', item.name], ['Sign-in', item.sql ? item.auth || 'None, anyone can call it' : null],
    ['Bad requests (4xx)', number(item.client_errors)], ['Server errors (5xx)', number(item.server_errors)],
    ['Since the start', number(item.requests_total) + ' requests, ' + number(item.errors_total) + ' errors'],
    ['Port', several() ? item.port : null]])
  const shown = filter === 'errors' ? finished.filter(item => item.status >= 400)
    : filter === 'slow' ? [...finished].sort((a, b) => b.duration_ms - a.duration_ms) : finished
  at('longer').hidden = shown.length <= length
  drawRequests(shown.slice(0, length), item => String(item.seq), item => [
    ['Error', item.error], ['Time', item.stages], ['Route', item.route_name], ['Rows', item.rows_out],
    ['Client', item.client_ip], ['Request ID', item.request_id], ['Port', several() ? item.port : null]],
    filter === 'errors' ? 'No recent request failed.' : '')
  at('queues-section').hidden = !list(data.queues).length
  drawQueues(list(data.queues), item => item.name, () => [])
  put(at('updated'), paused ? 'Paused at ' + new Date(data.now).toLocaleTimeString() : 'Updated ' + new Date(data.now).toLocaleTimeString())
}
const notice = text => { at('notice').hidden = !text; put(at('notice').firstElementChild, text) }

const show = signedIn => {
  at('signin').hidden = signedIn
  for (const id of ['page', 'updated', 'pause', 'leave']) at(id).hidden = !signedIn
  if (!signedIn) { data = null; previous = null; history.length = 0; finished = []; seen = 0; notice(''); at('credential').focus() }
}
const refresh = async asked => {
  clearTimeout(timer)
  try {
    const answer = await call('/data?after=' + seen)
    if (answer.status === 401 || answer.status === 403) {
      const body = await answer.json()
      const refusal = asked ? answer.status === 401 ? 'That key or token was not accepted.' : body.detail
        : data ? 'You were signed out. Sign in again.' : ''
      credential = ''
      show(false)
      return put(at('refused'), refusal)
    }
    if (!answer.ok) throw new Error((await answer.json()).detail)
    data = await answer.json()
    lastAnswer = Date.now()
    if (at('page').hidden) { show(true); at('credential').value = ''; put(at('refused'), '') }
    for (const id of cancels.keys()) if (!list(data.running).some(item => item.request_id === id)) cancels.delete(id)
    collect()
    remember()
    notice('')
    draw()
  } catch (error) {
    const text = error instanceof TypeError || error.name === 'TimeoutError'
      ? 'The server is not answering. It may have stopped, or every worker may be busy. Trying again.'
      : 'The server could not report: ' + error.message
    if (data) notice(text + ' These numbers are from ' + new Date(lastAnswer).toLocaleTimeString() + '.')
    else { show(false); put(at('refused'), text) ; if (!asked) return }
  }
  if (data && !paused && !document.hidden) timer = setTimeout(refresh, EVERY_MS)
}

at('signin').addEventListener('submit', event => {
  event.preventDefault()
  credential = at('credential').value.trim()
  refresh(true)
})
at('leave').addEventListener('click', () => { credential = ''; clearTimeout(timer); show(false); put(at('refused'), '') })
at('pause').addEventListener('click', () => {
  paused = !paused
  put(at('pause'), paused ? 'Resume' : 'Pause')
  paused ? (clearTimeout(timer), draw()) : refresh()
})
const choose = (id, get, set) => {
  const buttons = [...at(id).children]
  const mark = () => buttons.forEach(button => button.setAttribute('aria-pressed', String(button.value === get())))
  buttons.forEach(button => button.addEventListener('click', () => { set(button.value); mark(); draw() }))
  mark()
}
at('longer').addEventListener('click', () => { length = 100; draw() })
choose('order', () => order, value => { order = value })
choose('filter', () => filter, value => { filter = value })
document.addEventListener('visibilitychange', () => { if (data && !paused && !document.hidden) refresh() })
refresh()
)JS";

} // namespace duckdb

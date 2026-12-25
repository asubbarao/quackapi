// Live channel page. Text from other people only ever goes through textContent.
const page = document.getElementById('channel');
const id = page.dataset.id, me = page.dataset.me, joined = page.dataset.joined === 'true';
const list = document.getElementById('messages'), problem = document.getElementById('problem');

async function api(method, path, body, headers = {}, tries = 20) {
  const res = await fetch('/api' + path, {
    method, headers: { 'Content-Type': 'application/json', ...headers }, body: body && JSON.stringify(body) });
  // Another request was writing. The key makes it safe to send the same thing again.
  if (res.status === 409 && headers['Idempotency-Key'] && tries) {
    await new Promise((r) => setTimeout(r, 50 + Math.random() * 100));
    return api(method, path, body, headers, tries - 1);
  }
  if (res.status === 401) location.href = '/login';
  if (!res.ok) {
    const { detail } = await res.json().catch(() => ({ detail: res.statusText }));
    throw new Error(res.status === 429 ? 'You are sending too fast. Wait a moment.'
      : typeof detail === 'string' ? detail : detail.map((d) => d.msg).join(', '));
  }
  return res.status === 204 ? null : res.json();
}
const say = (e) => { if (problem) problem.textContent = e ? e.message : ''; };

function bodyInto(span, text) {
  span.replaceChildren(...text.split(/(@[a-z0-9_]{2,32})/).map((part, i) => {
    if (i % 2 === 0) return document.createTextNode(part);
    const m = document.createElement('span'); m.className = 'mention'; m.textContent = part; return m;
  }));
}
function button(label, text, act) {
  const b = document.createElement('button');
  b.type = 'button'; b.textContent = text; b.setAttribute('aria-label', label);
  b.onclick = () => act().then(() => say(), say); return b;
}
function tools(li) {
  li.querySelector('.tools')?.remove();
  if (!joined || li.classList.contains('deleted')) return;
  const mid = li.dataset.id, span = document.createElement('span'); span.className = 'tools';
  span.append(button('Like', '👍', () => api('PUT', `/channels/${id}/messages/${mid}/reactions/${encodeURIComponent('👍')}`)));
  if (li.querySelector('b').textContent === me) {
    span.append(button('Edit', 'Edit', async () => {
      const text = prompt('Message', li.querySelector('.body').textContent);
      if (text) await api('PATCH', `/channels/${id}/messages/${mid}`, { text });
    }), button('Delete', 'Delete', () => api('DELETE', `/channels/${id}/messages/${mid}`)));
  }
  li.append(span);
}
function show(m) {
  let li = document.getElementById('m' + m.message_id);
  if (!li) {
    if (m.message_id <= Number(page.dataset.seq)) return; // older than what the page shows
    li = document.createElement('li'); li.id = 'm' + m.message_id; li.dataset.id = m.message_id;
    for (const [tag, cls] of [['b'], ['time'], ['span', 'body'], ['span', 'edited'], ['span', 'reactions']]) {
      const el = document.createElement(tag); if (cls) el.className = cls; li.append(el, ' ');
    }
    li.querySelector('b').textContent = m.author;
    li.querySelector('time').textContent = m.created_at.slice(11, 16);
    li.querySelector('.edited').textContent = '(edited)';
    list.append(li);
  }
  li.classList.toggle('deleted', m.deleted);
  if (m.deleted) li.querySelector('.body').textContent = 'This message was deleted';
  else bodyInto(li.querySelector('.body'), m.text);
  li.querySelector('.edited').hidden = !m.edited || m.deleted;
  li.querySelector('.reactions').replaceChildren(...m.reactions.map((r) => {
    const s = document.createElement('span'); s.textContent = `${r.emoji} ${r.count}`; s.title = r.names.join(', '); return s;
  }));
  tools(li);
}
list.querySelectorAll('li').forEach(tools);

// The browser reconnects by itself and sends the last event's id, so nothing is lost in between. The first
// answer repeats recent events; showing one again changes nothing.
const live = new EventSource(`/api/channels/${id}/events`);
let seen = Number(page.dataset.seq), reading;
for (const kind of ['created', 'edited', 'deleted', 'reaction']) {
  live.addEventListener(kind, (e) => {
    show(JSON.parse(e.data)); seen = Number(e.lastEventId);
    clearTimeout(reading); reading = setTimeout(markRead, 200);
  });
}
const markRead = () => { if (joined && !document.hidden) api('PUT', `/channels/${id}/read`, { up_to: seen }).catch(() => {}); };
document.addEventListener('visibilitychange', markRead); markRead();

const others = new EventSource(`/api/channels/${id}/presence`);
others.onmessage = (e) => {
  const now = JSON.parse(e.data), typing = now.typing.filter((n) => n !== me);
  document.getElementById('who').textContent =
    `Here: ${now.here.join(', ') || 'nobody'}` + (typing.length ? ` · ${typing.join(', ')} typing…` : '');
};
const unread = new EventSource('/api/unread');
unread.onmessage = (e) => {
  for (const c of JSON.parse(e.data).channels) {
    const badge = document.querySelector(`#channels [data-channel="${c.id}"] .unread`);
    if (badge) { badge.textContent = c.unread; badge.hidden = c.unread === 0 || String(c.id) === id; }
  }
};

const form = document.getElementById('send');
if (form) {
  const here = (typing) => api('PUT', `/channels/${id}/presence`, { typing }).catch(() => {});
  here(false); setInterval(() => here(false), 20000);
  let last = 0;
  form.text.addEventListener('input', () => { if (Date.now() - last > 2000) { last = Date.now(); here(true); } });
  form.addEventListener('submit', async (e) => {
    e.preventDefault();
    try {
      await api('POST', `/channels/${id}/messages`, { text: form.text.value }, { 'Idempotency-Key': crypto.randomUUID() });
      form.text.value = ''; last = 0; here(false); say();
    } catch (err) { say(err); }
  });
}

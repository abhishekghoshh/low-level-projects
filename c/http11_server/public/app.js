// http11_server Materialize client.
//
// Data flow: one paginated server query (?search=&done=&page=&per_page=)
// feeds both sections. Items arrive sorted by manual rank then
// last_modified DESC from the backend; the UI splits them into In
// Progress / Completed by the `done` flag. Search works twice:
// instantly on loaded items, and (debounced) as a server ?search=
// query. Toggling the checkbox PUTs {done} — the todo moves sections
// and stays until deleted; clicking again moves it back. Edit (modal)
// PUTs title/description/priority/due_at. Drag & drop reorders cards
// within a section or moves them between sections; every drop PUTs
// /api/todos/reorder so the order persists across reloads.
const API = "/api/todos";
const PER_PAGE = 10;

let currentPage = 1;
let serverQuery = "";        // last term sent to the server (?search=)
let loaded = [];             // items from the current server page
let allLoaded = [];          // accumulated for client-side filtering display is per-page
let toastTimer = null;
let searchTimer = null;

const $ = (id) => document.getElementById(id);

function escapeHtml(s) {
  return String(s == null ? "" : s).replace(/[&<>"']/g, (c) =>
    ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}

function fmtTs(sec) {
  if (!sec) return "N/A";
  return new Date(sec * 1000).toLocaleString();
}

function fmtDue(sec) {
  return sec ? new Date(sec * 1000).toLocaleString() : "N/A";
}

function prioLabel(p) {
  return { 1: "Low", 2: "Medium", 3: "High" }[p] || "Medium";
}

function prioColor(p) {
  return { 1: "green", 2: "amber darken-2", 3: "red" }[p] || "amber darken-2";
}

// Priority -> CSS color class (Low=green, Medium=amber, High=red).
function prioClass(p) {
  return { 1: "priority-low", 2: "priority-medium", 3: "priority-high" }[p] || "priority-medium";
}

// Keep a priority <select> tinted to match its current value.
function paintPrioritySelect(sel) {
  if (!sel) return;
  sel.classList.remove("prio-low", "prio-medium", "prio-high");
  sel.classList.add(prioClass(Number(sel.value)).replace("priority-", "prio-"));
}

// datetime-local value -> unix seconds (0 = N/A when blank)
function dueToUnix(v) {
  if (!v) return 0;
  const ms = new Date(v).getTime();
  return isNaN(ms) ? 0 : Math.floor(ms / 1000);
}

// unix seconds -> datetime-local value (local time, minute precision)
function unixToDueInput(sec) {
  if (!sec) return "";
  const d = new Date(sec * 1000);
  const pad = (n) => String(n).padStart(2, "0");
  return `${d.getFullYear()}-${pad(d.getMonth() + 1)}-${pad(d.getDate())}T${pad(d.getHours())}:${pad(d.getMinutes())}`;
}

async function fetchPage() {
  const qs = new URLSearchParams({ page: currentPage, per_page: PER_PAGE });
  if (serverQuery) qs.set("search", serverQuery);
  const res = await fetch(`${API}?${qs.toString()}`);
  const data = await res.json();
  // Envelope: {items,total,page,per_page,total_pages}; tolerate bare arrays.
  if (Array.isArray(data)) return { items: data, total: data.length, page: 1, total_pages: 1 };
  return data;
}

function todoItem(t, section) {
  const li = document.createElement("li");
  li.className = `collection-item draggable-card ${prioClass(t.priority)}${t.done ? " prio-done" : ""}`;
  li.dataset.id = t.id;
  li.setAttribute("draggable", "true");
  li.title = "Drag to reorder or move between sections";
  const checked = t.done ? "checked" : "";

  li.innerHTML = `
    <label>
      <input type="checkbox" class="filled-in toggle-done" data-id="${t.id}" ${checked}/>
      <span class="${t.done ? "done-title" : ""}"><strong>${escapeHtml(t.title)}</strong></span>
    </label>
    <span class="chip ${prioColor(t.priority)} white-text">${prioLabel(t.priority)} priority</span>
    <p class="meta">
      ${t.description ? `<span class="todo-desc">${escapeHtml(t.description)}</span><br/>` : ""}
      <span class="grey-text">Due: ${fmtDue(t.due_at)} · Updated: ${fmtTs(t.last_modified_timestamp)}</span>
    </p>
    <span class="item-actions">
      <a href="#!" class="edit-btn action-icon" data-id="${t.id}" title="Edit" aria-label="Edit todo"><i class="material-icons">edit</i></a>
      <a href="#!" class="delete-btn action-icon red-text" data-id="${t.id}" title="Delete" aria-label="Delete todo"><i class="material-icons">delete</i></a>
    </span>`;
  return li;
}

function render(items) {
  // Client-side instant filter over the loaded page (server already filtered too).
  const q = $("search").value.trim().toLowerCase();
  const visible = q
    ? items.filter((t) =>
        (t.title || "").toLowerCase().includes(q) ||
        (t.description || "").toLowerCase().includes(q))
    : items;

  const open = visible.filter((t) => !t.done);
  const done = visible.filter((t) => t.done);

  const inList = $("inprogress-list");
  const doneList = $("completed-list");
  inList.innerHTML = "";
  doneList.innerHTML = "";
  open.forEach((t) => inList.appendChild(todoItem(t, "inprogress")));
  done.forEach((t) => doneList.appendChild(todoItem(t, "completed")));

  $("inprogress-count").textContent = String(open.length);
  $("completed-count").textContent = String(done.length);
  $("inprogress-empty").style.display = open.length ? "none" : "block";
  $("completed-empty").style.display = done.length ? "none" : "block";

  document.querySelectorAll(".toggle-done").forEach((c) =>
    c.addEventListener("change", () => toggleDone(Number(c.dataset.id), c.checked)));
  document.querySelectorAll(".edit-btn").forEach((b) =>
    b.addEventListener("click", () => openEdit(Number(b.dataset.id))));
  document.querySelectorAll(".delete-btn").forEach((b) =>
    b.addEventListener("click", () => removeTodo(Number(b.dataset.id))));

  initDragAndDrop();
}

// ---------------------------------------------------------------------------
// Drag & drop: reorder within a section, or move between sections.
// HTML5 DnD for mouse; a long-press drag shim covers touch (pointer
// events would fight Materialize's touch scrolling, so touch uses a
// simple press-move-release clone).
// ---------------------------------------------------------------------------

let dragEl = null;

function sectionOf(listEl) {
  return listEl.id === "completed-list"; // true = completed section
}

function listIds(listEl) {
  return [...listEl.querySelectorAll(":scope > li[data-id]")].map((li) => Number(li.dataset.id));
}

function syncCardDoneState(card, done) {
  const checkbox = card.querySelector(".toggle-done");
  if (checkbox) checkbox.checked = done;
  card.classList.toggle("prio-done", done);
  const title = card.querySelector("label span");
  if (title) title.classList.toggle("done-title", done);
}

async function persistReorder(listEl) {
  const done = sectionOf(listEl);
  const ids = listIds(listEl);
  const res = await fetch(`${API}/reorder`, {
    method: "PUT",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ done, ids }),
  });
  if (!res.ok) { M.toast({ html: "Reorder failed — reloading" }); reload(); return; }
  // Reload so checkboxes/counts match the persisted done-state, and so
  // items dragged across sections appear correctly everywhere.
  reload();
}

function clearDropHints() {
  document.querySelectorAll(".drag-over").forEach((el) => el.classList.remove("drag-over"));
  document.querySelectorAll(".dragging").forEach((el) => el.classList.remove("dragging"));
}

function initDragAndDrop() {
  const lists = [$("inprogress-list"), $("completed-list")];

  // --- Mouse / HTML5 drag & drop ---
  document.querySelectorAll(".draggable-card").forEach((card) => {
    card.addEventListener("dragstart", (e) => {
      dragEl = card;
      card.classList.add("dragging");
      try {
        e.dataTransfer.effectAllowed = "move";
        e.dataTransfer.setData("text/plain", card.dataset.id);
      } catch (_) { /* some browsers restrict setData during tests */ }
    });
    card.addEventListener("dragend", () => {
      card.classList.remove("dragging");
      dragEl = null;
      clearDropHints();
    });
  });

  lists.forEach((list) => {
    list.addEventListener("dragover", (e) => {
      e.preventDefault();
      if (!dragEl) return;
      e.dataTransfer.dropEffect = "move";
      list.classList.add("drag-over");
      // Live-insert before the card under the cursor (classic sortable).
      const after = [...list.querySelectorAll(".draggable-card:not(.dragging)")].find((el) => {
        const box = el.getBoundingClientRect();
        return e.clientY < box.top + box.height / 2;
      });
      if (after) list.insertBefore(dragEl, after);
      else list.appendChild(dragEl);
    });
    list.addEventListener("dragleave", (e) => {
      if (!list.contains(e.relatedTarget)) list.classList.remove("drag-over");
    });
    list.addEventListener("drop", (e) => {
      e.preventDefault();
      list.classList.remove("drag-over");
      const srcList = dragEl ? dragEl.parentElement : null;
      const moved = dragEl;
      if (!moved) return;
      dragEl = null;
      moved.classList.remove("dragging");
      syncCardDoneState(moved, sectionOf(list));
      // Persist both affected sections (source may equal target).
      persistReorder(list);
      if (srcList && srcList !== list) persistReorder(srcList);
    });
  });

  initTouchDrag();
}

// --- Touch shim: long-press (450ms) picks the card up, move reorders,
// --- release drops. Beats Materialize scroll by requiring the hold.
function initTouchDrag() {
  let pressTimer = null;
  let active = null; // {card, startList, moved}

  document.querySelectorAll(".draggable-card").forEach((card) => {
    card.addEventListener("touchstart", (e) => {
      const t = e.touches[0];
      pressTimer = setTimeout(() => {
        active = { card, startList: card.parentElement, moved: false };
        card.classList.add("dragging");
        if (navigator.vibrate) navigator.vibrate(30);
      }, 450);
      card._touchStart = { x: t.clientX, y: t.clientY };
    }, { passive: true });

    card.addEventListener("touchmove", (e) => {
      if (!active || active.card !== card) {
        clearTimeout(pressTimer);
        return;
      }
      e.preventDefault();
      active.moved = true;
      const t = e.touches[0];
      document.querySelectorAll(".drag-over").forEach((el) => el.classList.remove("drag-over"));
      [$("inprogress-list"), $("completed-list")].forEach((list) => {
        const box = list.getBoundingClientRect();
        if (t.clientX >= box.left && t.clientX <= box.right &&
            t.clientY >= box.top && t.clientY <= box.bottom) {
          list.classList.add("drag-over");
          const after = [...list.querySelectorAll(".draggable-card:not(.dragging)")].find((el) => {
            const b = el.getBoundingClientRect();
            return t.clientY < b.top + b.height / 2;
          });
          if (after) list.insertBefore(card, after);
          else list.appendChild(card);
        }
      });
    }, { passive: false });

    const endTouch = () => {
      clearTimeout(pressTimer);
      if (!active || active.card !== card) return;
      card.classList.remove("dragging");
      const endList = card.parentElement;
      const moved = active.moved || endList !== active.startList;
      const startList = active.startList;
      active = null;
      clearDropHints();
      syncCardDoneState(card, sectionOf(endList));
      if (moved) {
        persistReorder(endList);
        if (startList !== endList) persistReorder(startList);
      }
    };
    card.addEventListener("touchend", endTouch);
    card.addEventListener("touchcancel", endTouch);
  });
}

function renderPagination(totalPages) {
  const ul = $("pagination");
  ul.innerHTML = "";
  if (totalPages <= 1) return;
  const mk = (label, page, disabled, active) => {
    const li = document.createElement("li");
    li.className = [disabled ? "disabled" : "waves-effect", active ? "active teal" : ""]
      .join(" ").trim();
    const a = document.createElement("a");
    a.href = "#!";
    a.innerHTML = label;
    a.addEventListener("click", (e) => { e.preventDefault(); if (!disabled && page !== currentPage) { currentPage = page; reload(); } });
    li.appendChild(a);
    ul.appendChild(li);
  };
  mk('<i class="material-icons">chevron_left</i>', currentPage - 1, currentPage <= 1, false);
  for (let p = 1; p <= totalPages; p++) mk(String(p), p, false, p === currentPage);
  mk('<i class="material-icons">chevron_right</i>', currentPage + 1, currentPage >= totalPages, false);
}

async function reload() {
  try {
    const data = await fetchPage();
    loaded = data.items || [];
    render(loaded);
    renderPagination(data.total_pages || 1);
    M.updateTextFields();
  } catch (e) {
    M.toast({ html: "Failed to load todos" });
  }
}

async function toggleDone(id, done) {
  const res = await fetch(`${API}/${id}`, {
    method: "PUT",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({ done }),
  });
  if (!res.ok) { M.toast({ html: "Update failed" }); reload(); return; }
  M.toast({ html: done ? "Moved to Completed" : "Moved to In Progress" });
  reload();
}

async function removeTodo(id) {
  await fetch(`${API}/${id}`, { method: "DELETE" });
  M.toast({ html: "Deleted" });
  reload();
}

function findLoaded(id) {
  return loaded.find((t) => t.id === id) || allLoaded.find((t) => t.id === id);
}

function openEdit(id) {
  const t = findLoaded(id);
  if (!t) { M.toast({ html: "Todo not loaded — change page/search" }); return; }
  $("edit-id").value = String(t.id);
  $("edit-title").value = t.title || "";
  $("edit-description").value = t.description || "";
  $("edit-priority").value = String(t.priority || 2);
  $("edit-due").value = unixToDueInput(t.due_at);
  $("edit-done").checked = !!t.done;
  paintPrioritySelect($("edit-priority"));
  M.updateTextFields();
  const sel = document.querySelector("#edit-priority");
  if (window.M && M.FormSelect) M.FormSelect.init([sel]);
  const modal = M.Modal.getInstance($("edit-modal"));
  if (modal) modal.open();
}

async function saveEdit(e) {
  e.preventDefault();
  const id = Number($("edit-id").value);
  const body = {
    title: $("edit-title").value.trim(),
    description: $("edit-description").value,
    priority: Number($("edit-priority").value),
    due_at: dueToUnix($("edit-due").value),
    done: $("edit-done").checked,
  };
  if (!body.title) { M.toast({ html: "Title is required" }); return; }
  const res = await fetch(`${API}/${id}`, {
    method: "PUT",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(body),
  });
  if (!res.ok) { M.toast({ html: "Save failed" }); return; }
  const modal = M.Modal.getInstance($("edit-modal"));
  if (modal) modal.close();
  M.toast({ html: "Todo updated" });
  reload();
}

// Create
$("todo-form").addEventListener("submit", async (e) => {
  e.preventDefault();
  const res = await fetch(API, {
    method: "POST",
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify({
      title: $("title").value.trim(),
      description: $("description").value,
      priority: Number($("priority").value),
      due_at: dueToUnix($("due_at").value),
      done: false,
    }),
  });
  if (!res.ok) { M.toast({ html: "Create failed" }); return; }
  e.target.reset();
  $("todo-form").querySelectorAll("label").forEach((l) => l.classList.remove("active"));
  currentPage = 1;
  reload();
});

// Search: instant client filter + debounced server query (resets to page 1)
$("search").addEventListener("input", () => {
  render(loaded); // instant
  clearTimeout(searchTimer);
  searchTimer = setTimeout(() => {
    serverQuery = $("search").value.trim();
    currentPage = 1;
    reload();
  }, 300);
});

$("edit-form").addEventListener("submit", saveEdit);

["priority", "edit-priority"].forEach((id) => {
  const sel = $(id);
  if (sel) sel.addEventListener("change", () => paintPrioritySelect(sel));
});

// Init Materialize components (guarded: CDN may be unavailable offline)
document.addEventListener("DOMContentLoaded", () => {
  paintPrioritySelect($("priority"));
  paintPrioritySelect($("edit-priority"));
  if (window.M) {
    M.AutoInit();
    M.Modal.init($("edit-modal"));
    const sel = document.querySelector("#priority");
    if (sel && M.FormSelect) M.FormSelect.init([sel]);
  }
  reload();
});

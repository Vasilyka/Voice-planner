"use strict";

const $ = (id) => document.getElementById(id);
const dialog = $("task-dialog");
const form = $("task-form");
const schedule = $("schedule");
const dayFormat = new Intl.DateTimeFormat("ru", {
  weekday: "long", day: "numeric", month: "long", timeZone: "UTC",
});
const monthFormat = new Intl.DateTimeFormat("ru", {
  month: "long", year: "numeric", timeZone: "UTC",
});
const todayFormat = new Intl.DateTimeFormat("sv-SE", {
  year: "numeric", month: "2-digit", day: "2-digit", timeZone: "Europe/Moscow",
});
const plural = new Intl.PluralRules("ru");
let today = todayFormat.format(new Date());
let selectedDate = today;
let visibleMonth = today.slice(0, 7);
let undatedView = false;
let showEarly = false;
let showLate = false;
let tasks = null;
let editing = null;
let opener = null;
let refreshRequest = null;
let saving = false;
let toastTimer;

function dateObject(date) {
  return new Date(date + "T00:00:00Z");
}

function shiftDate(date, count) {
  const value = dateObject(date);
  value.setUTCDate(value.getUTCDate() + count);
  return value.toISOString().slice(0, 10);
}

function nameOfDay(date) {
  return capitalize(dayFormat.format(dateObject(date)));
}

function nameOfMonth(month) {
  return capitalize(monthFormat.format(dateObject(month + "-01")));
}

function capitalize(text) {
  return text[0].toLocaleUpperCase("ru") + text.slice(1);
}

function hourLabel(hour) {
  return String(hour).padStart(2, "0") + ":00";
}

function element(tag, className, text) {
  const node = document.createElement(tag);
  node.className = className;
  if (text !== undefined) node.textContent = text;
  return node;
}

function button(className, text, label, action, focusKey) {
  const node = element("button", className, text);
  node.type = "button";
  if (label) {
    node.setAttribute("aria-label", label);
    node.title = label;
  }
  node.addEventListener("click", action);
  if (focusKey) node.dataset.focus = focusKey;
  return node;
}

function keepFocus(key) {
  if (!key) return;
  const target = Array.from(document.querySelectorAll("[data-focus]")).find((node) => node.dataset.focus === key);
  target?.focus({ preventScroll: true });
}

function selectDay(date) {
  if (date !== selectedDate) {
    showEarly = false;
    showLate = false;
  }
  selectedDate = date;
  visibleMonth = date.slice(0, 7);
  undatedView = false;
  render();
}

function changeMonth(offset) {
  const month = dateObject(visibleMonth + "-01");
  month.setUTCMonth(month.getUTCMonth() + offset);
  if (month.getUTCFullYear() >= 1 && month.getUTCFullYear() <= 9999) {
    visibleMonth = month.toISOString().slice(0, 7);
    render();
  }
}

function renderMonth() {
  $("month-label").textContent = nameOfMonth(visibleMonth);
  const grid = $("month-days");
  const first = dateObject(visibleMonth + "-01");
  const daysWithTasks = new Set((tasks ?? []).map((task) => task.due_date));
  const cells = document.createDocumentFragment();
  for (let blank = 0; blank < (first.getUTCDay() + 6) % 7; blank++) {
    cells.append(document.createElement("span"));
  }
  for (const date = new Date(first); date.getUTCMonth() === first.getUTCMonth(); date.setUTCDate(date.getUTCDate() + 1)) {
    const iso = date.toISOString().slice(0, 10);
    const cell = button("month-day", date.getUTCDate(), nameOfDay(iso), () => selectDay(iso), "day-" + iso);
    cell.setAttribute("aria-pressed", String(!undatedView && iso === selectedDate));
    if (iso === today) cell.setAttribute("aria-current", "date");
    cell.classList.toggle("has-tasks", daysWithTasks.has(iso));
    cells.append(cell);
  }
  grid.replaceChildren(cells);
}

function taskCard(task) {
  const card = element("article", "task " + task.priority);
  const done = task.status === "done";
  card.classList.toggle("done", done);
  const label = done ? "Вернуть в активные" : "Отметить выполненным";
  const toggle = button("task-toggle", "", label + ": " + task.title, () => {
    changeStatus(task, done ? "pending" : "done", done ? "Дело снова активно" : "Дело выполнено");
  }, "toggle-" + task.id);
  toggle.setAttribute("aria-pressed", String(done));
  const check = element("span", "task-check", done ? "✓" : "");
  check.setAttribute("aria-hidden", "true");
  toggle.append(check);

  const edit = button("task-edit", "", "Изменить: " + task.title, () => openForm(task), "edit-" + task.id);
  edit.append(element("span", "task-title", task.title));
  const meta = element("span", "task-meta");
  if (task.due_time) {
    const time = element("time", "", task.due_time);
    time.dateTime = task.due_time;
    meta.append(time);
  }
  if (task.priority === "high") meta.append(element("span", "", "Высокий приоритет"));
  if (task.needs_clarification) meta.append(element("span", "", "Требует уточнения"));
  if (task.note) meta.append(element("span", "", task.note));
  if (meta.childElementCount) edit.append(meta);

  const remove = button("task-delete", "×", "Удалить: " + task.title, () => {
    if (window.confirm("Удалить «" + task.title + "»?")) changeStatus(task, "deleted", "Дело удалено");
  }, "delete-" + task.id);
  card.append(toggle, edit, remove);
  return card;
}

function slot(label, entries, time) {
  const row = element("div", time ? "slot" : "slot all-day");
  const items = element("div", "slot-tasks");
  items.append(...entries.map(taskCard));
  const addLabel = time ? "Добавить дело на " + time : "Добавить дело без времени";
  const add = button("add-slot", "+", addLabel, () => openForm(null, time), "slot-" + label);
  row.append(element("div", "slot-label", label), items, add);
  return row;
}

function hourExpander(key, text, expanded, action) {
  const control = button("hour-expander", (expanded ? "− " : "+ ") + text, null, action, key);
  control.setAttribute("aria-expanded", String(expanded));
  return control;
}

function renderSchedule(dayTasks) {
  if (tasks === null) return;
  if (undatedView) {
    if (!dayTasks.length) {
      schedule.replaceChildren(element("p", "empty-message", "Дел без даты пока нет."));
      return;
    }
    const list = element("div", "undated-tasks");
    list.append(...dayTasks.map(taskCard));
    schedule.replaceChildren(list);
    return;
  }

  const byHour = Array.from({ length: 24 }, () => []);
  const withoutTime = [];
  for (const task of dayTasks) {
    if (task.due_time) byHour[Number(task.due_time.slice(0, 2))].push(task);
    else withoutTime.push(task);
  }
  const first = byHour.findIndex((entries, hour) => entries.length || hour === 8);
  const last = byHour.findLastIndex((entries, hour) => entries.length || hour === 20);
  const rows = [slot("Без времени", withoutTime, null)];
  if (first > 0) {
    const text = (showEarly ? "Свернуть " : "Показать ") + "00:00–" + hourLabel(first - 1);
    rows.push(hourExpander("early", text, showEarly, () => { showEarly = !showEarly; render(); }));
  }
  for (let hour = showEarly ? 0 : first; hour <= (showLate ? 23 : last); hour++) {
    rows.push(slot(hourLabel(hour), byHour[hour], hourLabel(hour)));
  }
  if (last < 23) {
    const text = (showLate ? "Свернуть " : "Показать ") + hourLabel(last + 1) + "–23:00";
    rows.push(hourExpander("late", text, showLate, () => { showLate = !showLate; render(); }));
  }
  schedule.replaceChildren(...rows);
}

function render() {
  const focused = document.activeElement?.dataset.focus;
  renderMonth();
  const undatedTasks = (tasks ?? []).filter((task) => !task.due_date);
  const dayTasks = undatedView ? undatedTasks : (tasks ?? []).filter((task) => task.due_date === selectedDate);
  $("undated").setAttribute("aria-pressed", String(undatedView));
  $("undated-count").textContent = tasks ? undatedTasks.filter((task) => task.status === "pending").length : "";
  $("prev-day").disabled = undatedView || selectedDate === "0001-01-01";
  $("next-day").disabled = undatedView || selectedDate === "9999-12-31";
  $("prev-month").disabled = visibleMonth === "0001-01";
  $("next-month").disabled = visibleMonth === "9999-12";
  $("day-context").textContent = undatedView ? "Голосовой планировщик" : "Календарь на день";
  $("day-label").textContent = undatedView ? "Дела без даты" : nameOfDay(selectedDate);
  if (tasks !== null) {
    const count = dayTasks.length;
    const done = dayTasks.filter((task) => task.status === "done").length;
    const noun = { one: "дело", few: "дела", many: "дел" }[plural.select(count)] ?? "дел";
    $("day-summary").textContent = count ? count + " " + noun + (done ? " · выполнено " + done : "") : "Пока нет дел";
  }
  $("timezone").hidden = undatedView;
  renderSchedule(dayTasks);
  keepFocus(focused);
}

async function request(path, options = {}) {
  const response = await fetch(path, { cache: "no-store", ...options });
  if (response.status === 401) window.location.assign("/login");
  if (!response.ok) {
    const data = await response.json().catch(() => ({}));
    if (typeof data.detail === "string") throw new Error(data.detail);
    if (Array.isArray(data.detail) && response.status === 422) {
      throw new Error("Проверьте название, дату и время.");
    }
    throw new Error("Сервер вернул ошибку (" + response.status + ").");
  }
  return response;
}

function refresh() {
  if (refreshRequest) return refreshRequest;
  refreshRequest = (async () => {
    try {
      const response = await request("/api/calendar");
      const data = await response.json();
      const nextTasks = data.tasks;
      const changed = today !== data.today || JSON.stringify(tasks) !== JSON.stringify(nextTasks);
      if (tasks === null && selectedDate === today) {
        selectedDate = data.today;
        visibleMonth = data.today.slice(0, 7);
      }
      today = data.today;
      tasks = nextTasks;
      $("connection").hidden = true;
      if (changed) render();
    } catch {
      $("connection-message").textContent = "Не удалось обновить календарь. Проверьте подключение к серверу.";
      $("connection").hidden = false;
      if (tasks === null) schedule.replaceChildren();
    } finally {
      refreshRequest = null;
    }
  })();
  return refreshRequest;
}

function announce(message) {
  clearTimeout(toastTimer);
  $("toast").textContent = message;
  toastTimer = setTimeout(() => { $("toast").textContent = ""; }, 4500);
}

function openForm(task, defaultTime = null) {
  if (saving) return;
  editing = task;
  opener = document.activeElement?.dataset.focus;
  form.reset();
  $("dialog-title").textContent = task ? "Изменить дело" : "Новое дело";
  $("form-error").hidden = true;
  form.elements.title.setCustomValidity("");
  form.elements.title.value = task?.title ?? "";
  form.elements.due_date.value = task ? task.due_date ?? "" : undatedView ? "" : selectedDate;
  form.elements.due_time.value = task ? task.due_time ?? "" : defaultTime ?? "";
  form.elements.priority.value = task?.priority ?? "normal";
  form.elements.note.value = task?.note ?? "";
  form.elements.needs_clarification.checked = Boolean(task?.needs_clarification);
  $("clarification-label").hidden = !task?.needs_clarification;
  dialog.showModal();
}

async function sendMutation(path, method, value) {
  if (refreshRequest) await refreshRequest;
  await request(path, {
    method,
    headers: { "Content-Type": "application/json" },
    body: JSON.stringify(value),
  });
}

function taskUrl(task, suffix = "") {
  return "/api/calendar/tasks/" + encodeURIComponent(task.id) + suffix + "?version=" + task.event_version;
}

async function changeStatus(task, status, message) {
  if (saving) return;
  saving = true;
  try {
    await sendMutation(taskUrl(task, "/status"), "PATCH", { status });
    announce(message);
  } catch (error) {
    announce(error.message);
  } finally {
    await refresh();
    saving = false;
  }
}

form.addEventListener("submit", async (event) => {
  event.preventDefault();
  if (saving) return;
  const fields = form.elements;
  const title = fields.title.value.trim();
  if (!title) {
    fields.title.setCustomValidity("Введите название дела.");
    fields.title.reportValidity();
    return;
  }
  const details = {
    title,
    due_date: fields.due_date.value || null,
    due_time: fields.due_time.value || null,
    priority: fields.priority.value,
    note: fields.note.value.trim(),
    needs_clarification: fields.needs_clarification.checked,
  };
  const task = editing;
  saving = true;
  $("save-task").disabled = true;
  $("form-error").hidden = true;
  try {
    await sendMutation(task ? taskUrl(task) : "/api/calendar/tasks", task ? "PUT" : "POST", details);
    dialog.close();
    announce(task ? "Изменения сохранены" : "Дело добавлено");
    await refresh();
    if (details.due_date) selectDay(details.due_date);
    else {
      undatedView = true;
      render();
    }
  } catch (error) {
    $("form-error").textContent = error.message;
    $("form-error").hidden = false;
  } finally {
    saving = false;
    $("save-task").disabled = false;
  }
});

form.elements.title.addEventListener("input", () => form.elements.title.setCustomValidity(""));
dialog.addEventListener("cancel", (event) => { if (saving) event.preventDefault(); });
dialog.addEventListener("close", () => keepFocus(opener));
dialog.querySelectorAll(".close-dialog").forEach((control) => {
  control.addEventListener("click", () => { if (!saving) dialog.close(); });
});
$("new-task").addEventListener("click", () => openForm(null));
$("prev-month").addEventListener("click", () => changeMonth(-1));
$("next-month").addEventListener("click", () => changeMonth(1));
$("prev-day").addEventListener("click", () => selectDay(shiftDate(selectedDate, -1)));
$("next-day").addEventListener("click", () => selectDay(shiftDate(selectedDate, 1)));
$("today").addEventListener("click", () => selectDay(today));
$("undated").addEventListener("click", () => { undatedView = !undatedView; render(); });
$("reload").addEventListener("click", refresh);
document.addEventListener("visibilitychange", () => { if (!document.hidden && !saving) refresh(); });
setInterval(() => { if (!document.hidden && !saving) refresh(); }, 10000);
render();
refresh();

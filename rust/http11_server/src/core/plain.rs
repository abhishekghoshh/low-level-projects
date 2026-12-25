//! JSON → plain-text transcoding for `Accept: text/plain`.
//!
//! Port of `json_to_plain_text` in C `src/business/interceptors.c`
//! (the transcoding half lives in `core` here because it is generic
//! JSON-shape rendering with no todo-domain knowledge... except it
//! does know the todo shapes, exactly like C's version).
//!
//! Handles the shapes this app emits: error objects (`error: …`),
//! todo entities (field-per-line), list envelopes (`count: N` plus
//! one `- [#id] title (done=…, priority=…)` line per item), and bare
//! arrays. Anything else (or unparseable input) is copied verbatim.
//!
//! `due_at` is formatted `YYYY-MM-DD HH:MM` in local time when > 0,
//! else `N/A`, matching the C `strftime`/`localtime_r` behaviour.
//! Without a chrono dependency the civil-date conversion is done
//! arithmetically (Howard Hinnant's algorithm) on the UTC instant,
//! then shifted by the local UTC offset from `libc::localtime_r`.

use serde_json::Value;

/// Transcode a JSON body to readable plain text (see module docs).
pub fn json_to_plain_text(json: &str) -> String {
    let Ok(root) = serde_json::from_str::<Value>(json) else {
        return json.to_string();
    };
    match &root {
        Value::Object(map) => {
            if let Some(err) = map.get("error").and_then(Value::as_str) {
                return format!("error: {err}\n");
            }
            if let Some(items) = map.get("items").and_then(Value::as_array) {
                let total = map
                    .get("total")
                    .and_then(Value::as_i64)
                    .unwrap_or(items.len() as i64);
                let mut out = format!("count: {total}\n");
                for item in items {
                    out.push_str(&list_line(item));
                }
                return out;
            }
            if let Some(title) = map.get("title").and_then(Value::as_str) {
                let id = map.get("id").and_then(Value::as_i64).unwrap_or(0);
                let done = map.get("done").and_then(Value::as_bool).unwrap_or(false);
                let desc = map.get("description").and_then(Value::as_str).unwrap_or("");
                let priority = map.get("priority").and_then(Value::as_i64).unwrap_or(0);
                let due = map.get("due_at").and_then(Value::as_i64).unwrap_or(0);
                let ts = map
                    .get("last_modified_timestamp")
                    .and_then(Value::as_i64)
                    .unwrap_or(0);
                return format!(
                    "id: {id}\ndone: {}\ntitle: {title}\ndescription: {desc}\n\
                     priority: {priority}\ndue_at: {}\nlast_modified_timestamp: {ts}\n",
                    done,
                    format_due(due),
                );
            }
            json.to_string()
        }
        Value::Array(items) => {
            let mut out = format!("count: {}\n", items.len());
            for item in items {
                out.push_str(&list_line(item));
            }
            out
        }
        _ => json.to_string(),
    }
}

/// One list-envelope item line: `- [#id] title (done=…, priority=…)\n`.
fn list_line(item: &Value) -> String {
    let id = item.get("id").and_then(Value::as_i64).unwrap_or(0);
    let title = item.get("title").and_then(Value::as_str).unwrap_or("");
    let done = item.get("done").and_then(Value::as_bool).unwrap_or(false);
    let priority = item.get("priority").and_then(Value::as_i64).unwrap_or(0);
    format!("- [#{id}] {title} (done={done}, priority={priority})\n")
}

/// Format unix seconds as `YYYY-MM-DD HH:MM` local time, or `N/A`
/// when `due <= 0` — the exact C plain-format semantics.
pub fn format_due(due: i64) -> String {
    if due <= 0 {
        return "N/A".to_string();
    }
    let local = due + local_utc_offset_seconds(due);
    let days = local.div_euclid(86_400);
    let secs = local.rem_euclid(86_400);
    let (y, m, d) = civil_from_days(days);
    format!(
        "{y:04}-{m:02}-{d:02} {:02}:{:02}",
        secs / 3600,
        (secs % 3600) / 60
    )
}

/// Howard Hinnant's `civil_from_days`: days since 1970-01-01 →
/// (year, month, day) proleptic Gregorian. `pub(crate)` so the
/// cache interceptor's IMF-fixdate formatter (UTC date rendering)
/// reuses the same conversion instead of duplicating the math.
pub(crate) fn civil_from_days(z_in: i64) -> (i64, u32, u32) {
    let z = z_in + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = z - era * 146_097; // [0, 146096]
    let yoe = (doe - doe / 1460 + doe / 36_524 - doe / 146_096) / 365; // [0, 399]
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100); // [0, 365]
    let m = if mp_of(doy) < 10 {
        mp_of(doy) + 3
    } else {
        mp_of(doy) - 9
    };
    let d = (doy - (153 * mp_of(doy) + 2) / 5 + 1) as u32; // [1, 31]
    let m = m as u32;
    (if m <= 2 { y + 1 } else { y }, m, d)
}

/// Month-prime helper for `civil_from_days` (Hinnant's `mp`).
fn mp_of(doy: i64) -> i64 {
    (5 * doy + 2) / 153
}

/// Local UTC offset (seconds) at instant `t`, via `libc::localtime_r`
/// (`tm_gmtoff` where available; falls back to 0/UTC). Only used for
/// the cosmetic plain-text due format.
fn local_utc_offset_seconds(t: i64) -> i64 {
    #[cfg(unix)]
    {
        let time = t as libc::time_t;
        let mut tm = std::mem::MaybeUninit::<libc::tm>::uninit();
        // WHY unsafe: &time is a live time_t; localtime_r writes a
        // fully-initialized tm through the second pointer when it
        // returns non-NULL — checked before any read.
        let ok = unsafe { libc::localtime_r(&time, tm.as_mut_ptr()) };
        if !ok.is_null() {
            // SAFETY: non-NULL return means tm was initialized.
            let tm = unsafe { tm.assume_init() };
            #[cfg(any(target_os = "macos", target_os = "linux", target_os = "freebsd"))]
            {
                return tm.tm_gmtoff;
            }
            #[cfg(not(any(target_os = "macos", target_os = "linux", target_os = "freebsd")))]
            {
                let _ = tm;
            }
        }
    }
    0
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn entity_list_error_and_fallback_formats() {
        // Entity with due 0 -> N/A.
        let out = json_to_plain_text(
            "{\"id\":7,\"done\":true,\"title\":\"T\",\"description\":\"D\",\
             \"priority\":3,\"due_at\":0,\"sort_order\":-1,\"last_modified_timestamp\":99}",
        );
        assert!(out.starts_with("id: 7\n"), "{out}");
        assert!(out.contains("done: true\n"), "{out}");
        assert!(out.contains("title: T\n"), "{out}");
        assert!(out.contains("description: D\n"), "{out}");
        assert!(out.contains("priority: 3\n"), "{out}");
        assert!(out.contains("due_at: N/A\n"), "{out}");
        assert!(out.contains("last_modified_timestamp: 99\n"), "{out}");

        // List envelope mirrors C: count from `total`, one line/item.
        let out = json_to_plain_text(
            "{\"items\":[{\"id\":1,\"title\":\"a\",\"done\":false,\"priority\":1}],\
             \"total\":5,\"page\":1,\"per_page\":1,\"total_pages\":5}",
        );
        assert_eq!(out, "count: 5\n- [#1] a (done=false, priority=1)\n");

        // Bare array.
        let out = json_to_plain_text("[{\"id\":2,\"title\":\"b\",\"done\":true,\"priority\":2}]");
        assert_eq!(out, "count: 1\n- [#2] b (done=true, priority=2)\n");

        // Error object.
        assert_eq!(
            json_to_plain_text("{\"error\":\"TODO not found\"}"),
            "error: TODO not found\n"
        );

        // Unparseable / other shapes copied verbatim.
        assert_eq!(json_to_plain_text("not json"), "not json");
        assert_eq!(
            json_to_plain_text("{\"deleted\":true}"),
            "{\"deleted\":true}"
        );
        assert_eq!(json_to_plain_text("{}"), "{}");
    }

    #[test]
    fn due_formatting_epochs() {
        assert_eq!(format_due(0), "N/A");
        assert_eq!(format_due(-5), "N/A");
        // 2024-01-01 00:00:00 UTC epoch; offset shifts the wall clock,
        // so only assert shape + length.
        let s = format_due(1_704_067_200);
        assert_eq!(s.len(), 16, "{s}");
        assert!(s.starts_with("202"), "{s}");
        assert_eq!(civil_from_days(0), (1970, 1, 1));
        assert_eq!(civil_from_days(19_723), (2024, 1, 1));
        assert_eq!(civil_from_days(-1), (1969, 12, 31));
    }
}

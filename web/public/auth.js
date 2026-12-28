/* Crumblt Phase 3 auth client.
   Uses the official Supabase JS client over CDN; config comes from
   /config.js (window.CRUMBLT_SUPABASE). With no keys configured the
   site runs in demo mode: nav shows "Log in (demo)" and the login
   page explains the one-time Supabase setup instead of erroring. */
(function () {
  var cfg = window.CRUMBLT_SUPABASE || {};
  var configured = !!(cfg.url && cfg.anonKey && cfg.anonKey.indexOf("YOUR-") !== 0);
  var client = null;
  var readyPromise = null;

  function ready() {
    if (!configured) return Promise.resolve(null);
    if (client) return Promise.resolve(client);
    if (!readyPromise) {
      readyPromise = new Promise(function (resolve) {
        function init() {
          try {
            client = window.supabase.createClient(cfg.url, cfg.anonKey);
          } catch (e) {
            client = null;
          }
          resolve(client);
        }
        if (window.supabase) { init(); return; }
        var s = document.createElement("script");
        s.src = "https://cdn.jsdelivr.net/npm/@supabase/supabase-js@2";
        s.onload = init;
        s.onerror = function () { resolve(null); };
        document.head.appendChild(s);
      });
    }
    return readyPromise;
  }

  function authState() {
    return ready().then(function (c) {
      if (!c) return { user: null, profile: null };
      return c.auth.getSession().then(function (r) {
        var user = (r && r.data && r.data.session && r.data.session.user) || null;
        if (!user) return { user: null, profile: null };
        return c.from("profiles").select("*").eq("id", user.id).maybeSingle()
          .then(function (p) { return { user: user, profile: (p && p.data) || null }; })
          .catch(function () { return { user: user, profile: null }; });
      });
    });
  }

  function paintNav() {
    var nodes = document.querySelectorAll("[data-auth-nav]");
    if (!nodes.length) return;
    authState().then(function (st) {
      nodes.forEach(function (el) {
        if (st.user) {
          var name = (st.profile && (st.profile.display_name || st.profile.username)) || st.user.email || "Account";
          el.innerHTML = "";
          var span = document.createElement("span");
          span.className = "nav-user";
          span.textContent = name + " ";
          var a = document.createElement("a");
          a.href = "/login.html";
          a.textContent = "Account";
          span.appendChild(a);
          el.appendChild(span);
        } else {
          el.innerHTML = '<a href="/login.html">' + (configured ? "Log in" : "Log in (demo)") + "</a>";
        }
      });
    });
  }

  window.CRUMBLT_AUTH = {
    configured: configured,
    client: ready,
    state: authState
  };

  document.addEventListener("DOMContentLoaded", paintNav);
})();
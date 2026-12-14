// Renders the News & Publications page (docs/news.md) from window.DAQIRI_NEWS
// (docs/javascripts/news-data.js). Does nothing on pages without #daqiri-news.
(function () {
  "use strict";

  var root = document.getElementById("daqiri-news");
  if (!root) return;

  var SECTIONS = ["nvidia", "partner", "research", "resources"];
  var LABELS = { nvidia: "NVIDIA story", partner: "Partner story", research: "Research", resources: "Resource" };
  var NVIDIA_LIMIT = 2;  // NVIDIA stories shown in the All view
  var PARTNER_LIMIT = 2; // partner stories shown in the All view
  var LATEST_COUNT = 3;

  // Decorative fallback card image, embedded so no extra file or path is needed.
  var FALLBACK = "data:image/svg+xml," + encodeURIComponent(
    '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 900 260" preserveAspectRatio="xMidYMid slice">' +
    '<defs><linearGradient id="g" x2="1" y2="1"><stop stop-color="#173522"/><stop offset="1" stop-color="#4a7335"/></linearGradient></defs>' +
    '<rect width="900" height="260" fill="url(#g)"/>' +
    '<g fill="none" stroke="#a9d978" opacity=".35"><path d="M-50 200L165 40 310 160 470 15 670 190 960 5"/>' +
    '<path d="M-50 250L165 90 310 210 470 65 670 240 960 55"/><path d="M-50 150L165 -10 310 110 470 -35 670 140 960 -45"/></g>' +
    '<g fill="#b5f05e" opacity=".7"><circle cx="165" cy="40" r="5"/><circle cx="310" cy="160" r="5"/>' +
    '<circle cx="470" cy="65" r="5"/><circle cx="670" cy="190" r="5"/></g></svg>'
  );

  var status = document.getElementById("news-status");
  var dataset = window.DAQIRI_NEWS;
  if (!dataset || !Array.isArray(dataset.items)) {
    status.textContent = "Publication data is unavailable.";
    return;
  }

  function safeUrl(value) {
    try {
      var u = new URL(value);
      return /^https?:$/.test(u.protocol) ? u.href : "";
    } catch (e) {
      return "";
    }
  }

  function esc(value) {
    return String(value == null ? "" : value).replace(/[&<>"']/g, function (ch) {
      return { "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[ch];
    });
  }

  function fmtDate(value) {
    var m = /^(\d{4})-(\d{2})-(\d{2})$/.exec(value || "");
    if (!m) return "Date to be confirmed";
    return new Date(Date.UTC(+m[1], +m[2] - 1, +m[3])).toLocaleDateString("en-US", {
      year: "numeric", month: "short", day: "numeric", timeZone: "UTC"
    });
  }

  var items = dataset.items
    .filter(function (i) { return i && SECTIONS.indexOf(i.section) >= 0 && i.title && safeUrl(i.url); })
    .sort(function (a, b) {
      return (b.date || "").localeCompare(a.date || "") || a.title.localeCompare(b.title);
    });

  function bySection(section) {
    return items.filter(function (i) { return i.section === section; });
  }

  function meta(i) {
    return esc(i.type || LABELS[i.section]) + ' <span aria-hidden="true">·</span> <span class="news-date">' + esc(fmtDate(i.date)) + "</span>";
  }

  function readLink(i, cls) {
    return '<a class="' + cls + '" href="' + esc(safeUrl(i.url)) + '" target="_blank" rel="noopener noreferrer">Read at ' +
      esc(i.publisher || "source") + " ↗</a>";
  }

  function latestCard(i) {
    return '<a class="news-latest-card" href="' + esc(safeUrl(i.url)) + '" target="_blank" rel="noopener noreferrer">' +
      '<div class="news-meta">' + meta(i) + "</div><h3>" + esc(i.title) + "</h3>" +
      '<span class="news-link">Read at ' + esc(i.publisher || "source") + " ↗</span></a>";
  }

  function storyCard(i) {
    var image = typeof i.image === "string" && /^[a-zA-Z0-9_./-]+\.(svg|png|jpe?g|webp)$/i.test(i.image) && i.image.indexOf("..") < 0 ? i.image : "";
    var src = image || FALLBACK;
    var alt = image ? (i.imageAlt || "") : "";
    return '<article class="news-story-card"><div class="news-story-visual"><img src="' + esc(src) + '" alt="' + esc(alt) + '" loading="lazy"></div>' +
      '<div class="news-story-body"><div class="news-meta">' + meta(i) + (i.publisher ? " <span>" + esc(i.publisher) + "</span>" : "") + "</div>" +
      "<h3>" + esc(i.title) + "</h3><p>" + esc(i.summary || "") + "</p>" + readLink(i, "news-link") + "</div></article>";
  }

  function researchItem(i) {
    var links = [{ label: i.section === "research" ? "Read paper" : "Open resource", url: i.url }]
      .concat(Array.isArray(i.links) ? i.links : [])
      .filter(function (l) { return safeUrl(l.url); });
    return '<article class="news-research-item"><div class="news-meta">' + esc(i.type || LABELS[i.section]) +
      '<span class="news-date">' + esc(fmtDate(i.date)) + "</span></div>" +
      "<div><h3>" + esc(i.title) + "</h3><p>" + esc(i.summary || "") + "</p><p>" + esc(i.publisher || "") +
      (i.partner ? " · " + esc(i.partner) : "") + "</p></div>" +
      '<div class="news-research-links">' + links.map(function (l) {
        return '<a href="' + esc(safeUrl(l.url)) + '" target="_blank" rel="noopener noreferrer">' + esc(l.label || "Open") + " ↗</a>";
      }).join("") + "</div></article>";
  }

  function put(id, html, emptyText) {
    document.getElementById(id).innerHTML = html || '<p class="news-empty">' + emptyText + "</p>";
  }

  var nvidiaItems = bySection("nvidia");
  var partnerItems = bySection("partner");
  var nvidiaArchive = document.getElementById("news-nvidia-archive");
  var partnerArchive = document.getElementById("news-partner-archive");

  function renderNvidia(showAll) {
    var shown = showAll ? nvidiaItems : nvidiaItems.slice(0, NVIDIA_LIMIT);
    put("news-nvidia-list", shown.map(storyCard).join(""), "No published items in this section yet.");
    nvidiaArchive.hidden = showAll || nvidiaItems.length <= NVIDIA_LIMIT;
  }

  function renderPartner(showAll) {
    var shown = showAll ? partnerItems : partnerItems.slice(0, PARTNER_LIMIT);
    put("news-partner-list", shown.map(storyCard).join(""), "No published items in this section yet.");
    partnerArchive.hidden = showAll || partnerItems.length <= PARTNER_LIMIT;
  }

  put("news-latest-list", items.slice(0, LATEST_COUNT).map(latestCard).join(""), "No published items are available yet.");
  ["research", "resources"].forEach(function (section) {
    put("news-" + section + "-list", bySection(section).map(researchItem).join(""), "No published items in this section yet.");
  });
  renderNvidia(false);
  renderPartner(false);

  var resourcesAvailable = items.some(function (i) { return i.section === "resources"; });
  root.querySelector('[data-section="resources"]').hidden = !resourcesAvailable;
  root.querySelector('[data-filter="resources"]').hidden = !resourcesAvailable;

  var allSummary = items.length + " published " + (items.length === 1 ? "item" : "items") +
    " in the collection; showing up to " + NVIDIA_LIMIT + " NVIDIA stories and " + PARTNER_LIMIT + " partner stories.";
  status.textContent = allSummary;

  var buttons = root.querySelectorAll(".news-filter");
  function select(selected) {
    var chosen;
    buttons.forEach(function (b) {
      var active = b.dataset.filter === selected;
      if (active) chosen = b;
      b.classList.toggle("is-active", active);
      b.setAttribute("aria-pressed", String(active));
    });
    root.querySelectorAll("[data-section]").forEach(function (section) {
      section.hidden = (section.dataset.section === "resources" && !resourcesAvailable) ||
        (selected !== "all" && section.dataset.section !== selected);
    });
    renderNvidia(selected === "nvidia");
    renderPartner(selected === "partner");
    var count = selected === "all" ? items.length : bySection(selected).length;
    status.textContent = selected === "all"
      ? allSummary
      : count + " " + (count === 1 ? "publication" : "publications") + " shown in " + chosen.textContent + ".";
  }

  buttons.forEach(function (b) {
    b.addEventListener("click", function () { select(b.dataset.filter); });
  });
  nvidiaArchive.addEventListener("click", function () {
    select("nvidia");
    document.getElementById("news-nvidia-title").scrollIntoView({ behavior: "smooth", block: "start" });
  });
  partnerArchive.addEventListener("click", function () {
    select("partner");
    document.getElementById("news-partner-title").scrollIntoView({ behavior: "smooth", block: "start" });
  });
})();

"use strict";
"require form";
"require view";
"require tools.widgets as widgets";
"require fs";
"require uci";
"require ui";

return view.extend({
  normalizeListenValues: function (value) {
    var input = Array.isArray(value) ? value : value ? [value] : [];
    var values = [];

    for (var i = 0; i < input.length; i++) {
      var listen = String(input[i]).trim();
      if (listen) {
        values.push(listen);
      }
    }

    return values;
  },

  getListenValues: function (section_id) {
    return this.normalizeListenValues(
      uci.get("rtp2httpd", section_id, "listen")
    );
  },

  parseListenValue: function (value) {
    var listen = String(value || "").trim();
    var host = null;
    var port = null;
    var match;
    var pos;

    if (!listen) {
      return null;
    }

    if (listen.charAt(0) === "/") {
      if (/\s/.test(listen)) {
        return null;
      }
      return {
        host: null,
        port: null,
        socketPath: listen,
      };
    }

    if (/^\d+$/.test(listen)) {
      port = listen;
    } else if (listen.charAt(0) === "[") {
      match = listen.match(/^\[([^\]]+)\]:(\d+)$/);
      if (!match) {
        return null;
      }
      host = "[" + match[1] + "]";
      port = match[2];
    } else {
      pos = listen.lastIndexOf(":");
      if (pos <= 0 || pos !== listen.indexOf(":")) {
        return null;
      }
      host = listen.substring(0, pos);
      port = listen.substring(pos + 1);
    }

    if (!/^\d+$/.test(port)) {
      return null;
    }

    var portNumber = Number(port);
    if (portNumber < 1 || portNumber > 65535) {
      return null;
    }

    if (host !== null) {
      if (
        host === "*" ||
        host.indexOf("/") >= 0 ||
        /\s/.test(host)
      ) {
        return null;
      }
    }

    return {
      host: host,
      port: port,
      socketPath: null,
    };
  },

  validateListenValue: function (value) {
    var listen = String(value || "").trim();

    if (!listen) {
      return true;
    }

    if (/^\*:/.test(listen)) {
      return _(
        "Use a bare port such as 5140 to listen on all addresses; *:5140 is not supported here."
      );
    }

    if (!this.parseListenValue(listen)) {
      return _(
        "Use port, address:port, hostname:port, [IPv6]:port, or an absolute Unix socket path, for example 5140, 192.168.1.1:8081, or /var/run/rtp2httpd.sock."
      );
    }

    return true;
  },

  getPrimaryListenTarget: function (section_id) {
    var values = this.getListenValues(section_id);
    var target = null;
    var port;

    for (var i = 0; i < values.length; i++) {
      target = this.parseListenValue(values[i]);
      if (target && target.port) {
        return target;
      }
    }

    port = uci.get("rtp2httpd", section_id, "port") || "5140";
    return this.parseListenValue(port) || { host: null, port: "5140" };
  },

  // Helper function to open a page (status or player)
  openPage: function (section_id, pageType) {
    var self = this;
    var pathConfigKey =
      pageType === "status" ? "status-page-path" : "player-page-path";
    var uciPathKey =
      pageType === "status" ? "status_page_path" : "player_page_path";
    var defaultPath = pageType === "status" ? "/status" : "/player";

    return Promise.all([
      uci.load("rtp2httpd"),
      fs.read("/etc/rtp2httpd.conf").catch(function () {
        return "";
      }),
    ]).then(function (results) {
      var port = "5140"; // default port
      var token = null;
      var pagePath = defaultPath;
      var appPathPrefix = "";
      var hostname = null;
      var listenTarget = null;
      var use_config_file = uci.get("rtp2httpd", section_id, "use_config_file");

      if (use_config_file === "1") {
        // Parse port, token, hostname and page path from config file content
        var configContent = results[1];
        var portMatch = configContent.match(/^\s*\*\s+(\d+)\s*$/m);
        if (!portMatch) {
          // Try alternative format: hostname port
          portMatch = configContent.match(/^\s*[^\s]+\s+(\d+)\s*$/m);
        }
        if (portMatch && portMatch[1]) {
          port = portMatch[1];
        }
        // Parse hostname from config file
        var hostnameMatch = configContent.match(
          /^\s*hostname\s*=?\s*(.+?)\s*$/m
        );
        if (hostnameMatch && hostnameMatch[1]) {
          hostname = hostnameMatch[1];
        }
        // Parse r2h-token from config file
        var tokenMatch = configContent.match(/^\s*r2h-token\s*=?\s*(.+?)\s*$/m);
        if (tokenMatch && tokenMatch[1]) {
          token = tokenMatch[1];
        }
        // Parse page path from config file
        var pagePathRegex = new RegExp(
          "^\\s*" + pathConfigKey + "\\s*=?\\s*(.+?)\\s*$",
          "m"
        );
        var pagePathMatch = configContent.match(pagePathRegex);
        if (pagePathMatch && pagePathMatch[1]) {
          pagePath = pagePathMatch[1];
        }
        var appPathPrefixMatch = configContent.match(
          /^\s*app-path-prefix\s*=?\s*(.+?)\s*$/m
        );
        if (appPathPrefixMatch && appPathPrefixMatch[1]) {
          appPathPrefix = appPathPrefixMatch[1];
        }
      } else {
        // Get listen address, token, hostname and page path from UCI config
        listenTarget = self.getPrimaryListenTarget(section_id);
        port = listenTarget.port;
        token = uci.get("rtp2httpd", section_id, "r2h_token");
        hostname = uci.get("rtp2httpd", section_id, "hostname");
        pagePath = uci.get("rtp2httpd", section_id, uciPathKey) || defaultPath;
        appPathPrefix = uci.get("rtp2httpd", section_id, "app_path_prefix") || "";
      }

      // Ensure pagePath starts with /
      if (pagePath && !pagePath.startsWith("/")) {
        pagePath = "/" + pagePath;
      }
      appPathPrefix = (appPathPrefix || "").replace(/^\/+/, "").replace(/\/+$/, "");
      if (appPathPrefix) {
        appPathPrefix = "/" + appPathPrefix;
      }

      // Use configured hostname or fallback to window.location.hostname
      var targetHostname =
        hostname ||
        (listenTarget && listenTarget.host) ||
        window.location.hostname;

      // If hostname doesn't have protocol, prepend http:// for URL parsing
      var hasProtocol = /^https?:\/\//i.test(targetHostname);

      // Bracket bare IPv6 literals (multiple colons, no brackets) so URL
      // parsing and final URL construction are valid; also handle hosts
      // written with an explicit scheme (e.g. "http://::1")
      var schemeMatch = targetHostname.match(/^https?:\/\//i);
      var scheme = schemeMatch ? schemeMatch[0] : "";
      var authority = targetHostname.slice(scheme.length);
      if (
        authority.indexOf("[") === -1 &&
        authority.indexOf("/") === -1 &&
        authority.indexOf(":") !== authority.lastIndexOf(":")
      ) {
        targetHostname = scheme + "[" + authority + "]";
      }
      var urlToParse = hasProtocol
        ? targetHostname
        : "http://" + targetHostname;

      var url;
      try {
        url = new URL(urlToParse);
      } catch (e) {
        // Fallback if URL parsing fails
        var fallbackUrl = "http://" + targetHostname + ":" + port + pagePath;
        if (token) {
          fallbackUrl += "?r2h-token=" + encodeURIComponent(token);
        }
        window.open(fallbackUrl, "_blank");
        return;
      }

      // Build URL following get_server_address logic:
      // 1. If no protocol was in original hostname, use configured port
      // 2. If protocol was present, keep the port from URL (if any)
      var finalProtocol = url.protocol.replace(":", "");
      var finalHost = url.hostname;
      var finalPort = "";

      if (finalHost.indexOf(":") >= 0 && finalHost.charAt(0) !== "[") {
        finalHost = "[" + finalHost + "]";
      }

      if (!hasProtocol) {
        // No protocol in original hostname: use configured port if URL port is empty
        if (!url.port) {
          finalPort = port;
        } else {
          finalPort = url.port;
        }
      } else {
        // Protocol was present: keep URL's port (may be empty)
        finalPort = url.port;
      }

      // Build base URL: protocol://host[:port]
      // Omit port if it's default (http:80 or https:443) or empty
      var pageUrl;
      if (
        !finalPort ||
        (finalProtocol === "http" && finalPort === "80") ||
        (finalProtocol === "https" && finalPort === "443")
      ) {
        pageUrl = finalProtocol + "://" + finalHost;
      } else {
        pageUrl = finalProtocol + "://" + finalHost + ":" + finalPort;
      }

      // Add base path from hostname if present. rtp2httpd ignores hostname path
      // when app-path-prefix is configured, so the preview should do the same.
      var basePath = url.pathname;
      if (!appPathPrefix && basePath && basePath !== "/") {
        // Ensure base path ends with '/'
        if (!basePath.endsWith("/")) {
          pageUrl += basePath + "/";
        } else {
          pageUrl += basePath;
        }
        // Remove leading slash from pagePath to avoid double slash
        if (pagePath.startsWith("/")) {
          pagePath = pagePath.substring(1);
        }
      }

      if (appPathPrefix) {
        pageUrl += pageUrl.endsWith("/")
          ? appPathPrefix.substring(1)
          : appPathPrefix;
        if (pagePath.startsWith("/")) {
          pagePath = pagePath.substring(1);
        }
        if (!pageUrl.endsWith("/")) {
          pageUrl += "/";
        }
      }

      // Add the page path
      pageUrl += pagePath;

      // Add token if present
      if (token) {
        pageUrl += "?r2h-token=" + encodeURIComponent(token);
      }

      window.open(pageUrl, "_blank");
    });
  },

  render: function () {
    var m, s, o;
    var self = this;

    m = new form.Map(
      "rtp2httpd",
      _("rtp2httpd"),
      _(
        "rtp2httpd converts RTP/UDP/RTSP media into http stream. Here you can configure the settings."
      )
    );

    s = m.section(form.TypedSection, "rtp2httpd");
    s.anonymous = true;
    s.addremove = true;

    // Create tabs
    s.tab("basic", _("Basic Settings"));
    s.tab("network", _("Network & Performance"));
    s.tab("player", _("Player & M3U"));
    s.tab("advanced", _("Monitoring & Advanced"));
    s.tab("auth", _("Authentication"));

    // ===== TAB 1: Basic Settings =====
    o = s.taboption("basic", form.Flag, "disabled", _("Enabled"));
    o.enabled = "0";
    o.disabled = "1";
    o.default = o.enabled;
    o.rmempty = false;

    o = s.taboption(
      "basic",
      form.Flag,
      "respawn",
      _("Respawn"),
      _("Auto restart after crash")
    );
    o.default = "1";

    // Add "Use Config File" option
    o = s.taboption(
      "basic",
      form.Flag,
      "use_config_file",
      _("Use Config File"),
      _("Use config file instead of individual options")
    );
    o.default = "0";

    // Config file editor
    o = s.taboption(
      "basic",
      form.TextValue,
      "config_file_content",
      _("Config File Content"),
      _("Edit the content of /etc/rtp2httpd.conf")
    );
    o.rows = 40;
    o.cols = 80;
    o.monospace = true;
    o.depends("use_config_file", "1");
    o.load = function (section_id) {
      return fs
        .read("/etc/rtp2httpd.conf")
        .then(function (content) {
          return content || "";
        })
        .catch(function () {
          return "";
        });
    };
    o.write = function (section_id, value) {
      return fs.write("/etc/rtp2httpd.conf", value || "").then(function () {
        // Trigger service restart by touching a UCI value
        return uci.set(
          "rtp2httpd",
          section_id,
          "config_update_time",
          Date.now().toString()
        );
      });
    };

    o = s.taboption(
      "basic",
      form.DynamicList,
      "listen",
      _("Listen Addresses"),
      _(
        "HTTP listen addresses. Use a bare port for all addresses (e.g., 5140), address:port for IPv4/hostnames, [IPv6]:port, or an absolute Unix socket path."
      )
    );
    o.placeholder = "5140";
    o.rmempty = true;
    o.depends("use_config_file", "0");
    o.cfgvalue = function (section_id) {
      var values = self.getListenValues(section_id);
      var port;

      if (values.length > 0) {
        return values;
      }

      port = uci.get("rtp2httpd", section_id, "port");
      return port ? [port] : [];
    };
    o.formvalue = function (section_id) {
      var elem = this.getUIElement(section_id);

      return self.normalizeListenValues(elem ? elem.getValue() : null);
    };
    o.write = function (section_id, value) {
      var values = self.normalizeListenValues(value);
      var config = this.uciconfig || this.section.uciconfig || this.map.config;
      var sid = this.ucisection || section_id;
      var option = this.ucioption || this.option;

      if (values.length > 0) {
        this.map.data.set(config, sid, option, values);
      } else {
        this.map.data.unset(config, sid, option);
      }

      this.map.data.unset(config, sid, "port");
    };
    o.remove = function (section_id) {
      var config = this.uciconfig || this.section.uciconfig || this.map.config;
      var sid = this.ucisection || section_id;

      this.map.data.unset(config, sid, this.ucioption || this.option);
      this.map.data.unset(config, sid, "port");
    };
    o.validate = function (section_id, value) {
      return self.validateListenValue(value);
    };

    o = s.taboption("basic", form.ListValue, "verbose", _("Logging level"));
    o.value("0", "Fatal");
    o.value("1", "Error");
    o.value("2", "Warn");
    o.value("3", "Info");
    o.value("4", "Debug");
    o.default = "1";
    o.depends("use_config_file", "0");

    // ===== TAB 2: Network & Performance =====
    // Add "Advanced Interface Settings" option
    o = s.taboption(
      "network",
      form.Flag,
      "advanced_interface_settings",
      _("Advanced Interface Settings"),
      _("Configure separate interfaces for multicast, FCC and RTSP")
    );
    o.default = "0";
    o.depends("use_config_file", "0");

    // Simple interface setting (when advanced is disabled)
    o = s.taboption(
      "network",
      widgets.DeviceSelect,
      "upstream_interface",
      _("Upstream Interface"),
      _(
        "Default interface for all upstream traffic (multicast, FCC and RTSP). Leave empty to use routing table."
      )
    );
    o.noaliases = true;
    o.datatype = "interface";
    o.depends({ use_config_file: "0", advanced_interface_settings: "0" });

    // Advanced interface settings (when advanced is enabled)
    o = s.taboption(
      "network",
      widgets.DeviceSelect,
      "upstream_interface_multicast",
      _("Upstream Multicast Interface"),
      _(
        "Interface to use for multicast (RTP/UDP) upstream media stream (default: use routing table)"
      )
    );
    o.noaliases = true;
    o.datatype = "interface";
    o.depends({ use_config_file: "0", advanced_interface_settings: "1" });

    o = s.taboption(
      "network",
      widgets.DeviceSelect,
      "upstream_interface_fcc",
      _("Upstream FCC Interface"),
      _(
        "Interface to use for FCC unicast upstream media stream (default: use routing table)"
      )
    );
    o.noaliases = true;
    o.datatype = "interface";
    o.depends({ use_config_file: "0", advanced_interface_settings: "1" });

    o = s.taboption(
      "network",
      widgets.DeviceSelect,
      "upstream_interface_rtsp",
      _("Upstream RTSP Interface"),
      _(
        "Interface to use for RTSP unicast upstream media stream (default: use routing table)"
      )
    );
    o.noaliases = true;
    o.datatype = "interface";
    o.depends({ use_config_file: "0", advanced_interface_settings: "1" });

    o = s.taboption(
      "network",
      widgets.DeviceSelect,
      "upstream_interface_http",
      _("Upstream HTTP Proxy Interface"),
      _(
        "Interface to use for HTTP proxy upstream requests (default: use routing table)"
      )
    );
    o.noaliases = true;
    o.datatype = "interface";
    o.depends({ use_config_file: "0", advanced_interface_settings: "1" });

    o = s.taboption(
      "network",
      form.Value,
      "maxclients",
      _("Max clients allowed")
    );
    o.datatype = "range(1, 5000)";
    o.placeholder = "5";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "network",
      form.Value,
      "workers",
      _("Workers"),
      _(
        "Number of worker processes. Set to 1 for resource-constrained devices, or CPU cores for best performance."
      )
    );
    o.datatype = "range(1, 64)";
    o.placeholder = "1";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "network",
      form.Value,
      "buffer_pool_max_size",
      _("Buffer Pool Max Size"),
      _(
        "Maximum number of buffers in buffer pool. Each buffer is 1536 bytes. Default is 16384 (~24MB). Increase to improve throughput for multi-client concurrency."
      )
    );
    o.datatype = "range(1024, 1048576)";
    o.placeholder = "16384";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "network",
      form.Value,
      "udp_rcvbuf_size",
      _("UDP Receive Buffer Size"),
      _(
        "UDP socket receive buffer size in bytes. Applies to multicast, FCC, and RTSP sockets. Default is 524288 (512KB). For 4K IPTV streams at ~30 Mbps, 512KB provides ~140ms of buffering. Increase to reduce packet loss. Note: actual size may be limited by kernel parameter net.core.rmem_max."
      )
    );
    o.datatype = "range(65536, 16777216)";
    o.placeholder = "524288";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "network",
      form.Value,
      "mcast_rejoin_interval",
      _("Multicast Rejoin Interval"),
      _(
        "Periodic multicast rejoin interval in seconds (0=disabled, default 0). Enable this (e.g., 30-120 seconds) if your network switches timeout multicast memberships due to missing IGMP Query messages. Only use when experiencing multicast stream interruptions."
      )
    );
    o.datatype = "range(0, 86400)";
    o.placeholder = "0";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "network",
      form.Value,
      "fcc_listen_port_range",
      _("FCC Listen Port Range"),
      _(
        "Local UDP port range for FCC client sockets (format: start-end, e.g., 40000-40100). Leave empty to use random ports."
      )
    );
    o.placeholder = "begin-end";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "network",
      form.Value,
      "rtsp_stun_server",
      _("RTSP STUN Server"),
      _(
        "When RTSP server only supports UDP transport and client is behind NAT, try using STUN for NAT traversal (may not always succeed). Format: host:port or host (default port 3478). Example: stun.miwifi.com"
      )
    );
    o.placeholder = "stun.miwifi.com";
    o.depends("use_config_file", "0");

    // ===== TAB 3: Player & M3U =====
    o = s.taboption(
      "player",
      form.Value,
      "external_m3u",
      _("External M3U"),
      _(
        "Fetch M3U playlist from a URL (file://, http://, https:// supported). Example: https://example.com/playlist.m3u or file:///path/to/playlist.m3u"
      )
    );
    o.placeholder = "https://example.com/playlist.m3u";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "player",
      form.Value,
      "external_m3u_update_interval",
      _("External M3U Update Interval"),
      _(
        "External M3U automatic update interval in seconds (default: 7200 = 2 hours). Set to 0 to disable automatic updates."
      )
    );
    o.datatype = "uinteger";
    o.placeholder = "7200";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "player",
      form.Button,
      "_reload_m3u",
      _("Reload M3U / EPG"),
      _(
        "Make the running service download the external M3U playlist and EPG again and reload them now, without waiting for the update interval. Save & Apply pending changes first. In config file mode, /etc/rtp2httpd.conf is reloaded as well."
      )
    );
    o.inputtitle = _("Reload Now");
    o.inputstyle = "reload";
    o.onclick = function (ev, section_id) {
      return uci.load("rtp2httpd").then(function () {
        var use_config_file = uci.get(
          "rtp2httpd",
          section_id,
          "use_config_file"
        );

        // In UCI mode there is nothing to reload without an external M3U
        if (use_config_file !== "1") {
          var m3u = uci.get("rtp2httpd", section_id, "external_m3u");
          if (!m3u || m3u.trim() === "") {
            alert(_("Please configure External M3U URL first"));
            return;
          }
        }

        return fs
          .exec("/etc/init.d/rtp2httpd", ["reload_m3u"])
          .then(function (res) {
            if (res.code !== 0) {
              var output = (res.stderr || res.stdout || "").trim();
              throw new Error(output || "exit code " + res.code);
            }
            var message = E(
              "p",
              _(
                "M3U / EPG reload started. Check the status dashboard or system log for the result."
              )
            );
            if (ui.addTimeLimitedNotification) {
              ui.addTimeLimitedNotification(null, message, 5000, "info");
            } else {
              ui.addNotification(null, message, "info");
            }
          })
          .catch(function (err) {
            ui.addNotification(
              null,
              E("p", _("Failed to reload M3U / EPG: %s").format(err.message || err)),
              "danger"
            );
          });
      });
    };

    o = s.taboption(
      "player",
      form.Value,
      "player_page_path",
      _("Player Page Path"),
      _("URL path for the player page (default: /player)")
    );
    o.placeholder = "/player";
    o.depends("use_config_file", "0");

    // Warning message when M3U is not configured
    o = s.taboption("player", form.DummyValue, "_player_warning");
    o.rawhtml = true;
    o.default =
      '<div class="alert-message warning">' +
      _(
        "Note: The player page requires External M3U URL to be configured first."
      ) +
      "</div>";
    o.depends({ use_config_file: "0", external_m3u: "" });

    // Player page button with M3U validation
    o = s.taboption("player", form.Button, "_player_page", _("Player Page"));
    o.inputtitle = _("Open Player Page");
    o.inputstyle = "apply";
    o.onclick = function (ev, section_id) {
      return uci.load("rtp2httpd").then(function () {
        var use_config_file = uci.get(
          "rtp2httpd",
          section_id,
          "use_config_file"
        );

        // In config file mode, skip M3U validation (user manages config freely)
        if (use_config_file === "1") {
          return self.openPage(section_id, "player");
        }

        // In UCI mode, validate M3U is configured
        var m3u = uci.get("rtp2httpd", section_id, "external_m3u");
        if (!m3u || m3u.trim() === "") {
          alert(_("Please configure External M3U URL first"));
          return;
        }
        return self.openPage(section_id, "player");
      });
    };

    // ===== TAB 4: Monitoring & Advanced =====
    o = s.taboption(
      "advanced",
      form.Button,
      "_status_dashboard",
      _("Status Dashboard")
    );
    o.inputtitle = _("Open Status Dashboard");
    o.inputstyle = "apply";
    o.onclick = function (ev, section_id) {
      return self.openPage(section_id, "status");
    };

    o = s.taboption(
      "advanced",
      form.Value,
      "status_page_path",
      _("Status Page Path"),
      _("URL path for the status page (default: /status)")
    );
    o.placeholder = "/status";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "app_path_prefix",
      _("App Path Prefix"),
      _("Public mount path prefix for all rtp2httpd HTTP resources, for example /app/rtp2httpd.")
    );
    o.placeholder = "/app/rtp2httpd";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Flag,
      "use_relative_path_in_m3u",
      _("Use Relative Paths in M3U"),
      _(
        "When enabled, generated and rewritten M3U playlists omit the http://host prefix and use root-relative paths."
      )
    );
    o.default = "0";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "hostname",
      _("Hostname"),
      _(
        "When configured, HTTP Host header will be checked and must match this value to allow access."
      )
    );
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "r2h_token",
      _("R2H Token"),
      _(
        "If set, all HTTP requests must include r2h-token query parameter with matching value (e.g., http://server:port/rtp/ip:port?fcc=ip:port&r2h-token=your-token)"
      )
    );
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "cors_allow_origin",
      _("CORS Allow Origin"),
      _(
        "Set Access-Control-Allow-Origin header to enable CORS. Use * to allow all origins, or specify a domain (e.g., https://example.com). Leave empty to disable CORS."
      )
    );
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Flag,
      "xff",
      _("X-Forwarded-For"),
      _(
        "When enabled, uses HTTP X-Forwarded-For header as client address for status page display. Also accepts X-Forwarded-Host / X-Forwarded-Proto headers as the base URL for M3U playlist conversion. Only enable when running behind a reverse proxy."
      )
    );
    o.default = "0";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "access_log",
      _("Access Log Path"),
      _("Write one access log line for each media request. Leave empty to disable access logging.")
    );
    o.placeholder = "/tmp/rtp2httpd-access.log";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "log_format",
      _("Access Log Format"),
      _(
        "Nginx-style access log format. Empty uses the default format. Supported variables include $client_addr, $time_iso8601, $service_url, $service_type and $upstream_url."
      )
    );
    o.placeholder = '$client_addr [$time_iso8601] "$service_url" $service_type "$upstream_url"';
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "http_proxy_user_agent",
      _("HTTP Proxy User-Agent"),
      _(
        "Override the User-Agent header sent to upstream HTTP proxy requests. Leave empty to forward the client User-Agent as-is."
      )
    );
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "rtsp_user_agent",
      _("RTSP User-Agent"),
      _(
        "User-Agent header used for upstream RTSP requests. Leave empty to use the default rtp2httpd/{version}."
      )
    );
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Flag,
      "video_snapshot",
      _("Video Snapshot"),
      _(
        "Enable video snapshot feature. When enabled, clients can request snapshots with snapshot=1 query parameter"
      )
    );
    o.default = "0";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "advanced",
      form.Value,
      "ffmpeg_path",
      _("FFmpeg Path"),
      _(
        "Path to FFmpeg executable. Leave empty to use system PATH (default: ffmpeg)"
      )
    );
    o.placeholder = "ffmpeg";
    o.depends({ use_config_file: "0", video_snapshot: "1" });

    o = s.taboption(
      "advanced",
      form.Value,
      "ffmpeg_args",
      _("FFmpeg Arguments"),
      _(
        "Additional FFmpeg arguments for snapshot generation. Common options: -hwaccel none, -hwaccel auto, -hwaccel vaapi (for Intel GPU)"
      )
    );
    o.placeholder = "-hwaccel none";
    o.depends({ use_config_file: "0", video_snapshot: "1" });

    // ===== TAB 5: Authentication =====
    o = s.taboption(
      "auth",
      form.ListValue,
      "auth_mode",
      _("Authentication Mode"),
      _(
        "Built-in username/password protection for web pages, playlists, EPG and streams. Disabled keeps the default open access. HTTP Basic shows the browser login dialog and can be used by players. Web Login provides a built-in login page with a signed session cookie and also accepts Basic credentials for players."
      )
    );
    o.value("none", _("Disabled"));
    o.value("basic", _("HTTP Basic"));
    o.value("session", _("Web Login (Session Cookie)"));
    o.default = "none";
    o.depends("use_config_file", "0");

    o = s.taboption(
      "auth",
      form.Value,
      "auth_users",
      _("Users File"),
      _(
        "Path to the accounts file containing one username:crypt(3) password hash per line. Generate hashes with openssl passwd -6 or mkpasswd -m sha512. The editor below manages the default /etc/rtp2httpd.users file."
      )
    );
    o.placeholder = "/etc/rtp2httpd.users";
    o.depends({ use_config_file: "0", auth_mode: ["basic", "session"] });

    o = s.taboption(
      "auth",
      form.TextValue,
      "auth_users_content",
      _("Users File Content"),
      _(
        "Edit /etc/rtp2httpd.users. Each non-comment line is username:password-hash using crypt(3) format such as $6$ (SHA-512). Plaintext passwords are not accepted. Generate hashes with openssl passwd -6 or busybox mkpasswd -m sha512. Maximum 32 accounts."
      )
    );
    o.rows = 8;
    o.cols = 80;
    o.monospace = true;
    o.depends({ use_config_file: "0", auth_mode: ["basic", "session"] });
    o.load = function () {
      return fs
        .read("/etc/rtp2httpd.users")
        .then(function (content) {
          return content || "";
        })
        .catch(function () {
          return "";
        });
    };
    o.write = function (section_id, value) {
      return fs
        .write("/etc/rtp2httpd.users", value || "")
        .then(function () {
          return uci.set(
            "rtp2httpd",
            section_id,
            "config_update_time",
            Date.now().toString()
          );
        });
    };

    o = s.taboption(
      "auth",
      form.DynamicList,
      "auth_protect",
      _("Protected Resources"),
      _(
        "Resources that require authentication. Add one category per entry: player, status, playlist, epg, static, stream, or all. Leave empty to protect all resources. Add none to protect nothing."
      )
    );
    o.placeholder = "all";
    o.depends({ use_config_file: "0", auth_mode: ["basic", "session"] });
    o.validate = function (section_id, value) {
      var allowed = [
        "all",
        "none",
        "player",
        "status",
        "playlist",
        "epg",
        "static",
        "stream",
      ];
      var values = Array.isArray(value) ? value : [value];
      for (var i = 0; i < values.length; i++) {
        var item = String(values[i] || "").trim().toLowerCase();
        if (item && allowed.indexOf(item) < 0) {
          return _(
            "Use one of: all, none, player, status, playlist, epg, static, stream."
          );
        }
      }
      return true;
    };

    o = s.taboption(
      "auth",
      form.Value,
      "auth_session_timeout",
      _("Session Lifetime (seconds)"),
      _(
        "Validity period of the Web Login session cookie in seconds (default: 86400 = 24 hours)."
      )
    );
    o.datatype = "range(1,31536000)";
    o.placeholder = "86400";
    o.depends({ use_config_file: "0", auth_mode: "session" });

    o = s.taboption(
      "auth",
      form.Flag,
      "auth_skip_private",
      _("Skip Authentication for LAN IPs"),
      _(
        "Let clients connecting directly from private/LAN TCP addresses skip username/password verification while public clients still have to authenticate. Covers RFC1918/LAN, link-local, IPv6 ULA and CGNAT (100.64.0.0/10) addresses. Loopback (127.0.0.0/8, ::1), Unix sockets and any request carrying X-Forwarded-For are never skipped. Do not enable behind reverse proxies, NAT hairpin/SNAT or container port mappings unless clients connect directly. When r2h-token is also set, LAN clients still need a valid token or verified credentials; only password verification is skipped."
      )
    );
    o.default = "0";
    o.depends({ use_config_file: "0", auth_mode: ["basic", "session"] });

    return m.render();
  },
});

---
name: Security vulnerability
about: Report a security-related issue
---

# Before reporting

* Check that the version you are reporting against is listed under [supported versions](https://github.com/FreeRDP/FreeRDP/blob/master/SECURITY.md#supported-versions) in our `SECURITY.md`.
* For vulnerabilities rated **HIGH** or **CRITICAL**, or if you are unsure about the severity
  rating, please create a private [security advisory](https://github.com/FreeRDP/FreeRDP/security/advisories/new) instead of opening a public issue.
* Search our issue tracker to ensure the vulnerability has not already been reported.

---

# **Describe the vulnerability**

A clear and concise description of the security issue and its potential impact.

# **To reproduce**

Steps to reproduce the behavior:
1. Run or connect to '...'
2. Trigger '...'
3. Observe '...'
4. See error or unexpected behavior

# **Expected behavior**

A clear and concise description of what you expected to happen.

# **Screenshots or proof of concept**

If applicable, add screenshots, packet captures, or a proof-of-concept (PoC) to help explain the vulnerability.

# **Application details**

* FreeRDP version (`xfreerdp /version`)
* Command line used
* Output of `xfreerdp /buildconfig`
* Server OS and version you are connecting to
* Log output from a run with `/log-level:trace 2>&1 | tee log.txt` (if available)
* Build details (if self-compiled): tag, commit, or branch used, along with your CMake parameters and compiler version

# **Environment**

Please complete the following information:
* **OS:** [e.g., Linux, Windows, Android, macOS]
* **Version/Distribution:** [e.g., Debian 12, Windows 11, Android 14]
* **Architecture:** [e.g., amd64, arm64]

# **Additional context**

Add any other context about the vulnerability here. 

If you are pasting large logs or outputs, please wrap them in a collapsible `<details>` block so the report remains easy to read:

```html
<details><summary>Click to expand</summary>

Long text or log output here

</details>

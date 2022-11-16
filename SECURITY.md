# FreeRDP Security Policies and Procedures

This document describes the security policy and procedures for the [FreeRDP Project](https://github.com/FreeRDP/FreeRDP).
The following topics are covered:

* [Supported Versions](#supported-versions)
* [Reporting a Vulnerability](#reporting-a-vulnerability)
* [Disclosure Procedure](#disclosure-procedure)
* [Severity Classification](#freerdp-security-vulnerability-severity-classification)
* [Reporting Guidelines](#reporting-guidelines)

> **IMPORTANT NOTICE:** Please be aware of rogue sites offering bug bounties for FreeRDP vulnerabilities. These platforms do not forward reports to our team for patching; instead, they act as exploit brokers and sell the vulnerabilities to third parties. Even if the payout is tempting, please report issues directly to us instead.

## Supported versions

Security is very important to us; therefore, we strive to provide security updates and support for the latest stable version as well as the development branch.
Because our development branch, like the protocol itself, is a moving target, we do not request CVEs for issues that *only* affect the development branch.

The following table shows the currently supported versions:

| Version | Branch     | Supported          |
| ------- | ---------- | ------------------ |
| < 2.0.0 | stable-1.x | :x:                |
| 2.x.x   | stable-2.0 | :x:                |
| 3.x.x   | stable-3.0 | :white_check_mark: |
| -       | master     | :white_check_mark: |

## Reporting a vulnerability

In advance: **Thank you** for reporting a security vulnerability and helping make FreeRDP more secure!
We really appreciate your effort. Please let us know who we should credit or attribute the discovery to.

* For **HIGH** or **CRITICAL** vulnerabilities, or if you are in doubt about the severity rating, please open a private [security advisory on GitHub](https://github.com/FreeRDP/FreeRDP/security/advisories/new)[^1].
* For **LOW** or **MEDIUM** vulnerabilities please [open a public issue](https://github.com/FreeRDP/FreeRDP/issues/new?template=security.md) using our security template.

Once we receive a report, we will review it and respond as soon as possible.

## Disclosure procedure

When the FreeRDP team receives a report, one of the team members will be assigned as the primary contact. This contact will handle all further communication and coordinate the fix and release process.

How your report will be handled:

* **Acknowledgment:** Upon receiving a report, we will acknowledge receipt and review the reported issue(s) as soon as possible.
* **Triage & CVE:** Once confirmed, we will determine the affected versions. If the issue was not reported via GitHub, we will create a [GitHub security advisory draft](https://github.com/FreeRDP/FreeRDP/security/advisories) and request a CVE if applicable.
* **Remediation:** We will develop a fix on a private branch and audit the codebase for similar issues.
* **Release:** Once the fix is validated, we will publish a new release for all supported versions and make the security advisories public.

## FreeRDP security vulnerability severity classification

FreeRDP classifies security vulnerabilities into four severity levels based on the seriousness and potential impact of each issue: **Low**, **Medium**, **High**, and **Critical**.

The final severity classification is determined by the FreeRDP security team's evaluation of the vulnerability and its real-world consequences.

### Low

A security issue that is particularly difficult or unlikely to exploit or trigger in practice.

Issues that are likely to be detected through basic testing or ordinary usage are generally not considered more severe than Low.

### Medium

A security issue that is more practical to exploit or trigger than a Low-severity issue.

Exploitation may require fewer special conditions or affect more commonly used configurations, protocols, or features. A Medium-severity issue may have a meaningful security impact, but typically requires additional circumstances, specific conditions, or another vulnerability to result in a serious compromise.

### High

A security issue that represents a serious security risk with a realistic impact in real-world deployments.

Such vulnerabilities may directly compromise the confidentiality, integrity, or availability of systems, data, or resources. Exploitation or triggering of the issue is not particularly difficult and does not depend on highly unusual configurations or restrictive conditions. The vulnerability itself is sufficient to cause a significant security impact under realistic circumstances.

### Critical

A security issue that can be easily exploited by a remote attacker and results in a system compromise—such as arbitrary code execution—without requiring user interaction.

Any vulnerability that can be exploited pre-authentication is also strongly considered for this rating.

The vulnerability affects common FreeRDP configurations and has few practical restrictions or prerequisites for exploitation. Critical issues represent the highest level of risk and typically allow an attacker to compromise a system running FreeRDP with minimal effort, without requiring additional vulnerabilities or exceptional circumstances.

## Reporting guidelines

Below is a non-exhaustive list of issues that we **do not** consider security vulnerabilities:

* **Small memory leaks:** Minor leaks can happen. Small leaks that do not pose a realistic risk of memory starvation or Denial of Service (DoS) are treated as regular bugs, not security vulnerabilities.
* **Third-party dependency issues:** Do not report crashes or flaws caused by outdated, broken, or unsupported external dependencies, or issues that are already known upstream in those dependencies.
* **API misuse:** Crashes or undefined behavior caused by third-party clients misusing the FreeRDP API (such as calling deprecated functions improperly) should be reported to the respective client project, not as a FreeRDP vulnerability.
* **Experimental or non-default features:** Issues in code explicitly marked as experimental or testing that is disabled in the default build configuration.
* **Unexploitable crashes and NULL pointer dereferences:** Standard application crashes or NULL pointer dereferences that do not lead to privilege escalation, information disclosure, or arbitrary code execution (unless they represent a trivially triggerable remote DoS in a server component) should be filed as standard bug reports.
* **Deprecated ciphers and algorithms:** The Remote Desktop Protocol (RDP) unfortunately requires legacy algorithms such as MD4 or RC4 for protocol compatibility. The mere support or requirement of these algorithms is not considered a vulnerability. FreeRDP includes internal implementations of these algorithms as a fallback; however, if you find a specific implementation bug within them, please do report it.
* **Theoretical or unrealistic flaws:** Please do not report purely theoretical weaknesses or scenarios that cannot be realistically exploited in practice.

[^1]: https://docs.github.com/en/code-security/security-advisories/guidance-on-reporting-and-writing/privately-reporting-a-security-vulnerability

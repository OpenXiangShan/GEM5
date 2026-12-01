# SPDX-License-Identifier: BSD-3-Clause
from testlib import config, constants, gem5_verify_config, joinpath, verifier


class XSReplacementActivity(verifier.Verifier):
    def test(self, params):
        for stat in ("srripMisses", "brripMisses", "hitsByAccess::release",
                     "fillsByAccess::demand"):
            verifier.MatchFileRegex(
                rf"system\.cpu0\.l2\.cache\.replacement_policy\.{stat}\s+[1-9]\d*\s",
                ["stats.txt"],
            ).test(params)


# The small caches force Evict/snoop races and frequent clean copybacks.
# Require the load quota so that a tick-limit exit cannot pass the test.
for name, functional, options in (
    ("evict", 0, []),
    ("functional", 20, []),
    ("garnet", 20, ["--network=garnet", "--chi-l2-adapter=issue"]),
    ("xs_drrip", 20, ["--chi-l2-back-invalidate", "--chi-l2-adapter=issue",
                      "--chi-l2-replacement=xs-drrip", "--l2_size=8KiB"]),
    ("backinv_issue", 20, ["--chi-l2-back-invalidate", "--chi-l2-adapter=issue"]),
):
    checks = [verifier.MatchRegex(r"Exiting @ tick \d+ because maximum number of loads reached")]
    if name == "backinv_issue":
        checks.append(verifier.MatchFileRegex(
            r"system\.cpu\d+\.l2\.cache\.xs_adapter\.demandWaitCycles\s+[1-9]\d*\s",
            ["stats.txt"],
        ))
    if name == "xs_drrip":
        checks.append(XSReplacementActivity())
    gem5_verify_config(
        name="chi_l2_" + name,
        config=joinpath(config.base_dir, "configs", "example", "ruby_mem_test.py"),
        config_args=["--num-cpus=4", "--maxloads=10000", "--random-seed=5489",
                     "--mem-type=DDR4_2400_8x8",
                     "--functional=" + str(functional)] + options,
        valid_isas=(constants.riscv_tag,),
        protocol="CHI",
        verifiers=checks,
    )

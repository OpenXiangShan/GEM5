# SPDX-License-Identifier: BSD-3-Clause
from testlib import config, constants, gem5_verify_config, joinpath, verifier


# Require the quota exit so a tick-limit exit cannot pass.
for name, functional, options in (
    ("evict", 0, []),
    ("functional", 20, []),
    ("garnet", 20, ["--network=garnet"]),
):
    gem5_verify_config(
        name="chi_l2_" + name,
        config=joinpath(config.base_dir, "configs", "example", "ruby_mem_test.py"),
        config_args=["--num-cpus=4", "--maxloads=10000", "--random-seed=5489",
                     "--mem-type=DDR4_2400_8x8",
                     "--functional=" + str(functional)] + options,
        valid_isas=(constants.riscv_tag,),
        protocol="CHI",
        verifiers=[verifier.MatchRegex(
            r"Exiting @ tick \d+ because maximum number of loads reached"
        )],
    )

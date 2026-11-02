"""Turn PM100 (CINECA Marconi100 job table) into PULSE line format.

    python tools/pm100_to_lines.py job_table.parquet out.txt --from 2020-09-01 --to 2020-09-08

PM100: https://doi.org/10.5281/zenodo.10127767. Every job carries node, CPU and
memory power sampled every 20 s from its start; each sample becomes one point:

    node_power <job_id> <start + i*20 s, in ns> <watts> user=<id> nodes=<n>
"""

import argparse
import datetime

import duckdb


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("raw")
    ap.add_argument("out")
    ap.add_argument("--from", dest="start", default="2020-09-01")
    ap.add_argument("--to", dest="end", default="2020-09-08")
    a = ap.parse_args()

    start = datetime.date.fromisoformat(a.start)
    end = datetime.date.fromisoformat(a.end)
    raw = a.raw.replace("'", "''")
    con = duckdb.connect()
    con.execute(
        f"""
        create view jobs as
        select job_id, user_id, num_nodes_alloc, epoch_ns(start_time) as t0,
               node_power_consumption as node_power, cpu_power_consumption as cpu_power,
               mem_power_consumption as mem_power
        from read_parquet('{raw}')
        where start_time >= '{start}'::timestamptz and start_time < '{end}'::timestamptz
        """
    )
    parts = [
        f"""select '{m}' as metric, job_id, t0 + (i - 1) * 20000000000 as ts, w,
                   user_id, num_nodes_alloc
            from (select job_id, user_id, num_nodes_alloc, t0,
                         unnest({m}) as w, generate_subscripts({m}, 1) as i from jobs)"""
        for m in ("node_power", "cpu_power", "mem_power")
    ]
    con.execute(
        f"""
        copy (
            select metric || ' ' || job_id || ' ' || ts || ' ' || w
                   || ' user=' || user_id || ' nodes=' || num_nodes_alloc as line
            from ({" union all ".join(parts)})
            where w is not null
            order by ts, metric, job_id
        ) to '{a.out}' (format csv, header false, quote '', delimiter '\t')
        """
    )
    n = con.execute(f"select count(*) from read_csv('{a.out}', header=false, sep='\\t')").fetchone()[0]
    print(f"{n} points written to {a.out}")


if __name__ == "__main__":
    main()

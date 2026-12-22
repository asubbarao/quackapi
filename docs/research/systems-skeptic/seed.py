import duckdb
c = duckdb.connect('qa.duckdb')
for s in open('seed.sql').read().split(';\n'):
    if s.strip(): c.execute(s)
c.close()

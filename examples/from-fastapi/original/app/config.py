import os

DATABASE_URL = os.environ.get("CONDUIT_DATABASE_URL", "sqlite:///conduit.sqlite")
JWT_SECRET = os.environ["CONDUIT_SECRET"]  # no default: a secret that others know lets them sign in as anyone
JWT_ALGORITHM = "HS256"
TOKEN_LIFETIME_SECONDS = 7 * 24 * 3600

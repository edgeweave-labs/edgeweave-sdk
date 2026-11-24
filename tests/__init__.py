"""SDK tests never touch the host's own configuration and never need the platform, a board or a product."""
import os

# commits made by tests: the identity comes from git's own settings, so give it one that is not a real person's
for _k, _v in (("GIT_AUTHOR_NAME", "test"), ("GIT_AUTHOR_EMAIL", "test@example.invalid"),
               ("GIT_COMMITTER_NAME", "test"), ("GIT_COMMITTER_EMAIL", "test@example.invalid")):
    os.environ.setdefault(_k, _v)

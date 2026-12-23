"""The outsider route of the SDK: README steps work, documents resolve, and no
document links to a repository that is not public.

The network part (absolute links answering 200) runs in the GitHub workflow
(.github/workflows/outsider-route.yml), not here: this test runs the offline
part only. `make test` runs it, so a dangling link or a dead command breaks
the suite the same day.
"""
import sys
import unittest

sys.path.insert(0, "tools")
import check_doc_links as L  # noqa: E402
import check_outsider_route as O  # noqa: E402


class OutsiderRouteTests(unittest.TestCase):
    def test_every_relative_link_resolves(self):
        self.assertEqual(L.check(), [], "dangling relative link in the documents")

    def test_every_documented_weave_command_exists(self):
        self.assertEqual(O.command_problems(), [], "documents teach a command that does not exist")

    def test_no_link_to_an_unpublished_repository(self):
        """The main line never points at a repository an outsider cannot open.

        Reads the link targets as text, so it needs no network: anything under
        github.com/edgeweave-labs that is not public fails here, and the
        workflow's online check proves the rest answer 200.
        """
        import re
        from pathlib import Path

        public = {"edgeweave", "edgeweave-sdk", "molt", "borrowlink"}
        bad = []
        for p in O.doc_files():
            rel = p.relative_to(O.ROOT)
            if any(part in O.SKIP_DIRS for part in rel.parts):
                continue
            for n, line in enumerate(Path(p).read_text(encoding="utf-8").splitlines(), 1):
                for m in re.finditer(r"https?://\S+", re.sub(r"`[^`\n]*`", "", line)):
                    url = m.group(0).rstrip(").,;\"'")
                    repo = re.match(r"https://github\.com/edgeweave-labs/([A-Za-z0-9_.-]+?)(?:\.git)?(?=[/)\s\"\'#]|$)", url)
                    if repo and repo.group(1) not in public:
                        bad.append("%s:%d: links to an unpublished repository: %s" % (rel, n, url))
                    elif repo and "metalio" in url.lower():
                        bad.append("%s:%d: links to the unpublished Metalio product: %s" % (rel, n, url))
        self.assertEqual(bad, [], "main line links to an unpublished repository")


if __name__ == "__main__":
    unittest.main()

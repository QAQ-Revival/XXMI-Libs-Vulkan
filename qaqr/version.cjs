// QAQR numbers its build <upstream version>.<n>, n counting QAQR's own commits on top of that upstream release.
// The upstream tagged its releases vX.Y.Z-nhd.N while they followed the versions of the project it forked,
// and tags them vX.Y.Z since it numbers them on its own, from 2.0.0. A v1.x tag without -nhd is that project's.
function qaqrVersion(git) {
  const release = git(['describe', '--tags', '--match', 'v*-nhd.*', '--match', 'v[2-9].*', '--match', 'v[1-9][0-9]*', '--abbrev=0']);
  return `${release.slice(1)}.${git(['rev-list', '--count', '--no-merges', '--author=qaq-revival-publisher', '--author=mira-publisher', `${release}..HEAD`])}`;
}
module.exports = { qaqrVersion };

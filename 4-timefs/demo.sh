# Runs inside a mounted timefs:   ./run.sh 4 demo
show() { echo; echo "\$ $*"; bash -c "$*"; }

show 'echo "chapter 1: it was a dark night" > novel.txt; mkdir photos; echo mountain > photos/a.jpg'
sleep 2.2
show 'echo "chapter 1: lol" > novel.txt; rm -r photos'
echo "(Oh no. Both were the only copy.)"
sleep 2.2
show 'ls; cat novel.txt'
show 'ls .time'
echo
echo "Every number is the whole directory, as it was. 3s means: three seconds ago."
show 'cat .time/3s/novel.txt; ls .time/3s/photos'
show 'cp -r .time/3s/photos . && cp .time/3s/novel.txt . && cat novel.txt photos/a.jpg'
show 'echo hacked > .time/3s/novel.txt'
echo "(The past is read-only, for you and for everything you run.)"

#echo "# YADB" >> README.md
test -d .git || (git init && git remote add origin https://github.com/wode2016501/AndroidSurfaceImgui.git)
git add .
git commit -m "first commit"
git branch -M mainv1
git push --force -u origin mainv1


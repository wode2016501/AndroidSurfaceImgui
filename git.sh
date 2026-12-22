#echo "# YADB" >> README.md
test -d .git || (git init && git remote add origin https://github.com/wode2016501/AndroidSurfaceImgui.git)
git add .
git commit -m "first commit"
git branch -M imgui_1.93v1
git push -u origin imgui_1.93v1


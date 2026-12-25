TMPDIR_FOR_VERIFY="$TMPDIR/.vunzip"
mkdir "$TMPDIR_FOR_VERIFY"

abort_verify() {
  ui_print "*********************************************************"
  ui_print "! $1"
  ui_print "! This zip is corrupted, please download it from release source"
  sleep 3
  ui_print " "
  ui_print "+ Redirecting to official module release source"
  nohup am start -a android.intent.action.VIEW -d "https://github.com/meowdump/MeowZygisk" > /dev/null 2>&1 &
  abort    "*********************************************************"
}

# extract <zip> <file> <target dir> <junk paths>
extract() {
  zip=$1
  file=$2
  dir=$3
  junk_paths=$4
  [ -z "$junk_paths" ] && junk_paths=false
  opts="-o"
  [ "$junk_paths" = true ] && opts="-oj"

  file_path=""
  if [ "$junk_paths" = true ]; then
    file_path="$dir/$(basename "$file")"
  else
    file_path="$dir/$file"
  fi

  unzip $opts "$zip" "$file" -d "$dir" >&2
  [ -f "$file_path" ] || abort_verify "$file not exists"

  ui_print "- ✔ $file" >&1
}

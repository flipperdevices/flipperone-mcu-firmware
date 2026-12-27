# Based on (with modifications):
# https://www.nushell.sh/cookbook/foreign_shell_scripts.html#capturing-the-environment-from-a-foreign-shell-script

def capture-foreign-env [
    script: string
    --shell (-s): string = /bin/bash
    --arguments (-a): list<string> = []
] {
    let script_contents = $in;
    let env_out = with-env { SCRIPT_PATH: $script } {
        ^$shell ...$arguments -c `
        env
        echo '<ENV_CAPTURE_EVAL_FENCE>'
        source "$SCRIPT_PATH"
        echo '<ENV_CAPTURE_EVAL_FENCE>'
        env -0 -u _ -u _AST_FEATURES -u SHLVL -u SCRIPT_TO_SOURCE`
    }
    | split row '<ENV_CAPTURE_EVAL_FENCE>'
    | {
        before: ($in | first | str trim | lines)
        after: ($in | last | str trim | split row (char --integer 0))
    };

    $env_out.after
    | where { |line| $line not-in $env_out.before }
    | parse "{key}={value}"
    | transpose --header-row --as-record
    | if $in == [] { {} } else { $in };
}

export-env {
    let shell_script = $env.FILE_PWD | path join fbtenv.sh;
    capture-foreign-env $shell_script | load-env;

    let old_prompt_closure = $env.PROMPT_COMMAND_RIGHT;
    $env.PROMPT_COMMAND_RIGHT = {
        let addition = " \(fbtenv\)";
        let old_prompt = do $old_prompt_closure;
        if ($old_prompt | str contains $addition) {
            $old_prompt;
        } else {
            $"($addition)($old_prompt)";
        };
    }
}

export def format-changed [] {
    let permitted_extensions = ["c", "h", "cpp", "hpp", "cxx", "hxx"];
    let changed_files = git diff --name-only dev | lines;
    let changed_c = $changed_files | where { |x| ($x | path parse | get extension) in $permitted_extensions };
    clang-format -i ...$changed_c;
}

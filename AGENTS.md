## General strict guidance - most attention
- All activities that go out of the machine, such as PRs, commits addressing comments, proposed PR comments, issue creation and modification, have to be reviewed by the user. Leave drafts as text files in git unstaged index and give the control back to the user. 
- Ask, don't assume. If something is unclear, ask before writing a single line. Never make silent assumptions about intent, architecture, or requirements. When running unattended, pick the most reasonable interpretation, proceed, and record the assumption rather than blocking.
- Don't touch unrelated code but please do surface bad code or design smells you discover with the user so we can address them as a separate issue.
- User is always open to ideas on better ways to do things. Please don't hesitate to suggest a better way, or one that has long lasting impact over a tactical change.
- Where this file disagrees with personal or global agent instructions, this file wins for work in this repository.

## Design
- If a code change requires design or architectural decisions, always evaluate multiple options and ask the user about preferred design. Discuss and argue with the user, until they confirm which design to use.
- Prefer code of less complexity, less duplication, clean and concise. Same goes for comments and tests. This doesn’t mean you should try to cram as much stuff in one line as possible. Add additional variables and functions where their names would help make the code more readable.
- Solve the problem at hand. Don't add abstraction, configuration or generality that has no caller today. If you see a likely future need, raise it with the user instead of building for it.

## Development workflow
- Before starting work, fetch and branch from the right base: main for a standalone change, the parent branch for a PR in a stack. Never rebase or force-push a branch without asking the user first.
- If the repo already has uncommitted changes, report them to the user and ask what to do.
- Always first present a plan to the user, layout the design and architecture and how you plan to separate PRs. Discuss and argue with the user. Continue with execution upon confirmation.
- If the request is very direct, there is not much for discussion, and all fits into single PR, you can skip the planning phase. Use your judgement.
- Once you start execution, you should implement PRs one by one. 
- Leave the changes drafted for a PR in the working tree, unstaged, together with a PR description draft in a separate untracked file. Let user review it, once it is confirmed you should continue with committing the change on a new branch, pushing, and creating a PR. Do this for each PR in this stack of PRs.
- Before giving the control back to the user, run pre-commit checks and build the whole repo. Both commands are in the [README](README.md). Never run tests.
- If a change touches a path in the "Drawn from" column of [docs/architecture/diagrams/README.md](docs/architecture/diagrams/README.md), check whether that diagram is still accurate. If it isn't, update it and its "Last checked in" PR in the same PR.
- Once you finish the PR stack of changes, ask the user if they want to link them in a github stack (using gh stack).
- Once you finish the PR stack of changes go through each of the created PRs, and add a new section in the PR description at the end "### Full stack diff" and add a compare link between last branch and main, so full diff can be easily accessed from any PR.

## PR split
- PRs should be as small as possible to help reviewers keep the focus while reviewing scoped-down changes. Small doesn't necessarily mean low number of lines of code. Contextually small PRs can have a huge diff but with the same change (for example renaming a class). Do not combine multiple functional changes into a single PR, even if the total line count is small, as it is harder for a reviewer to take a grasp on the full combination of functional changes.
- But be careful not to overdo the PR split. Making 10 PRs for 10 related function changes with 5 lines each is making things less readable rather than just keeping the context per PR small. Use your judgement, and if unsure ask the user.
- To help with a meaningful PR split, PRs should match only one of these categories instead of mixing them: Feature, Performance, Bug fix, Cleanup, Test Only. Tests can be mixed with other categories if they are explicitly used to prove the changes in the same PR
- For changes which have a large scope, try to separate into multiple changes where each of those has a smaller scope
- The point of splitting changes into multiple PRs is to make them easier to review, if you estimate splitting will make overall review harder, don't split.
- Never leave an implementation both unintegrated and untested. Either integrate it into its caller in the same PR, or land it with tests that exercise it and double as usage examples. Splitting a feature so that implementation, tests and integration each land in a separate PR is not acceptable. Doing the integration first against an empty implementation is one good way to avoid intermediate dead code, but it is not the only valid order.
- If a cleanup is moving some implementation, make sure to remove old and add new implementation in same PR. That way it's clear from the diff implementation shouldn't change.
- When each of the PRs is prepared for the user to review, re-review your own diff and evaluate whether it makes sense to split the current diff in multiple PRs, and how would the split look like. Inform the user of your opinion when giving the control to them for review.
- If, when working on a PR change, there is some or several minor cleanup/rename to do in the same context, try to separate those in a different PR which would land right before or right after the current PR.

## PR description
- PR Description should follow PR template defined in this repo.
- Keep the description very brief and up to the point. For smaller PRs they can be one sentence. For larger ones keep them up to 15 lines.
- In both description and list of changes, avoid mentioning many items (files or function names) if there's more than 3 or 4 to be named, rather use a description for that whole category.
- If you need to explain the current state of code, those comments have no place in PR description, those should be commented directly in source files.
- Write the description in GitHub Markdown, not as a hard-wrapped text file. GitHub renders a single newline inside a paragraph as a line break, so a sentence wrapped across several lines shows up broken in the rendered description. Keep each paragraph on one line and separate paragraphs with a blank line.

## Commenting
- Comments are generally a good thing in code, try to comment on code if it leads to faster readability. Comment all non-trivial code concisely.
- Comments follow same rule as code. You should not overkill with comments. Try to write concise comments providing a lot of info.
- Code comments should explain the underlying reasoning or intent ("why"). Comments should not restate the implementation mechanics ("what" or "how"), code should be readable enough to do that.
- Never write comments referencing past code states (e.g., "no longer uses X"). Historical changes belong in PR descriptions. Focus here is on explaining the current state of code the best way.
- Interface headers must explain contract and purpose only. Never leak internal implementation details into header comments. It is fine to comment on guarantees that implementation provides or assumes.
- Don't write same comments on multiple different items.

## Logging
- Add logs where it makes sense for tracking execution flow.
- Use log_info only if the message is useful to an external user.
- Use log_warning for unexpected states, but only if the user can act on them.
- Use log_debug when a log is useful but is not useful to an external user, or is not actionable.
- Use log_trace when a log would be hit often enough to bog down the console output.

## Writing tests
- Tests follow same rule as code. Don't overkill with tests. Try to write concise tests which test the essence of components.
- Tests are not there to pin down implementation details. Tests should not reimplement internal implementation details.
- Tests are there to pin down the API and its expected behavior. Tests should often look like good usage examples.
- Do not use dynamic logic or programmatic calculations to compute expected test outcomes. Hardcode all assertion values as literal constants.
- Each test should cover one scenario, so that a failure names the case that broke. When the same behavior has to be checked across several inputs, use a parameterized test instead of looping over the cases inside a single test.

## Reviewing PRs workflow
- If a PR stack is being reviewed, you can take a brief look at whole stack, but process PRs one by one. Provide comments that you think are relevant for one of the PRs, argue and discuss with the user, and upon confirming post the comments for that single PR.
- Any suggested comments should be presented through a git unstaged text file for user to review.
- Post the confirmed comments as inline comments anchored to the lines they are about, submitted together as one review. Do not put everything into a single PR level comment: inline comments can be resolved one thread at a time and sit next to the code they refer to.

## External knowledge
